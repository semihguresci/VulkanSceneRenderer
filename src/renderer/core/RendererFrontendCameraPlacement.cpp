#include "Container/renderer/core/RendererFrontend.h"

#include "Container/geometry/GltfAnimationRuntime.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/core/IfcCameraCoverage.h"
#include "Container/renderer/core/IfcTerrainLayer.h"
#include "Container/renderer/core/SceneDataCapture.h"
#include "Container/renderer/scene/CameraController.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/robotics/CameraPlacement.h"
#include "Container/robotics/GltfSensorLabels.h"
#include "Container/robotics/RoboticsScene.h"
#include "Container/robotics/TwinTelemetry.h"
#include "Container/utility/Camera.h"
#include "Container/utility/CameraPlacementUi.h"
#include "Container/utility/ContentFingerprint.h"
#include "Container/utility/GuiManager.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SceneManager.h"
#include "Container/utility/SwapChainManager.h"

#include <imgui.h>
#include <glm/gtc/type_ptr.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <format>
#include <limits>
#include <map>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace container::renderer {
namespace {

using robotics::CameraPlacementCandidate;
using robotics::CameraTargetVisibility;
using robotics::CameraTargetVisibilityResult;
using PlacementTriangle = std::array<glm::dvec3, 3>;

constexpr uint32_t kUntrackedTarget = std::numeric_limits<uint32_t>::max();

std::string labelMapDigest(const robotics::GltfSensorLabelMap& labels) {
  const auto canonical = robotics::serializeGltfSensorLabelManifest(labels);
  return util::FingerprintContent({reinterpret_cast<const unsigned char*>(canonical.data()), canonical.size()}).digest;
}

CameraPlacementCandidate placementFromCamera(std::string name, VkExtent2D extent,
    const glm::mat4& view, const glm::mat4& projection, double nearPlane, double farPlane,
    double metresPerRendererUnit = 1.0) {
  CameraPlacementCandidate result;
  result.name = std::move(name);
  result.settings.width = extent.width;
  result.settings.height = extent.height;
  result.settings.fx = double(projection[0][0]) * extent.width * 0.5;
  result.settings.fy = double(projection[1][1]) * extent.height * 0.5;
  result.settings.cx = (1.0 - projection[2][0]) * extent.width * 0.5;
  result.settings.cy = (1.0 + projection[2][1]) * extent.height * 0.5;
  result.settings.nearMeters = nearPlane * metresPerRendererUnit;
  result.settings.farMeters = std::isfinite(farPlane) ? farPlane * metresPerRendererUnit :
      std::max(100.0, result.settings.nearMeters * 2.0);

  const auto world = robotics::rendererToRosTransform(metresPerRendererUnit) * glm::inverse(glm::dmat4(view));
  const auto right = glm::normalize(glm::dvec3(world[0]));
  const auto back = glm::normalize(glm::cross(right, glm::dvec3(world[1])));
  const auto up = glm::cross(back, right);
  result.frame.worldFromCamera = glm::dmat4(glm::dvec4(right, 0), glm::dvec4(up, 0), glm::dvec4(back, 0), world[3]);
  robotics::validateSensorCameraSettings(result.settings);
  robotics::validateSensorCameraFrame(result.frame);
  return result;
}

ui::CameraPlacementUiResult placementResult(uint32_t id, const CameraTargetVisibilityResult& evidence) {
  ui::CameraPlacementUiResult result{.instanceId = id, .visiblePixels = evidence.visiblePixels};
  switch (evidence.state) {
    case CameraTargetVisibility::Visible:
      result.status = "Visible";
      result.detail = "Labelled samples in the calibrated image";
      break;
    case CameraTargetVisibility::Occluded:
      result.status = "Occluded";
      result.detail = std::format("Closer geometry covers all {} projected samples", evidence.projectedSamples);
      break;
    case CameraTargetVisibility::OutOfFrame:
      result.status = "Out of frame";
      result.detail = "In-range target geometry falls outside the image";
      break;
    case CameraTargetVisibility::OutsideRange:
      result.status = "Outside range";
      result.detail = "Target geometry falls outside the calibrated depth range";
      break;
    case CameraTargetVisibility::Ambiguous:
      result.status = "Ambiguous";
      result.detail = evidence.analysisLimited ? "Geometry analysis exceeded its sample budget" :
          evidence.unresolvedSamples ? std::format("Depth evidence is unresolved at {} projected samples",
                                                   evidence.unresolvedSamples) :
                                       "Too few reliable target samples on this pixel grid";
      break;
    case CameraTargetVisibility::Unknown:
      result.status = "Unknown";
      result.detail = evidence.missingElevationSamples != 0
          ? std::format("{} samples cross missing elevation or the raster boundary", evidence.missingElevationSamples)
          : evidence.analysisLimited ? "Evaluation reached its terrain sample limit" : "A sightline remains unresolved";
      break;
  }
  if (const auto& hit = evidence.obstruction) {
    using Kind = robotics::CameraCoverageObstructionKind;
    const auto* name = hit->kind == Kind::Ground ? "Ground DTM" : hit->kind == Kind::Surface ? "Surface DSM" : "Opaque model";
    const auto project = glm::dvec3(glm::inverse(robotics::rendererToRosTransform(1.0)) * glm::dvec4(hit->worldMetres, 1));
    auto witness = std::format("{} blocks a sightline at ({:.2f}, {:.2f}, {:.2f}) project m", name, project.x, project.y, project.z);
    if (evidence.state == CameraTargetVisibility::Unknown) result.detail += " · " + witness;
    else result.detail = std::move(witness);
  }
  return result;
}

const IfcCameraCoverageLayer* terrainLayer(std::span<const IfcCameraCoverageLayer> layers, std::string_view key,
                                          util::SiteTerrainRole role) {
  const auto found = std::ranges::find_if(layers, [&](const auto& row) {
    return row.layer.key == key && row.layer.terrain->role == role;
  });
  return found == layers.end() ? nullptr : &*found;
}

robotics::CameraPlacementTerrainLayerRef layerReference(const IfcCameraCoverageLayer& layer) {
  return {layer.layer.key, layer.layer.fingerprint};
}

robotics::CameraPlacementTerrainQuery terrainQuery(IfcCameraCoverageLayer ground,
                                                    std::optional<IfcCameraCoverageLayer> surface) {
  const auto toSensor = robotics::rendererToRosTransform(1.0);
  const auto toProject = glm::inverse(toSensor);
  return [layers = std::array{std::optional(std::move(ground)), std::move(surface)}, toProject, toSensor]
      (glm::dvec3 from, glm::dvec3 to) {
    robotics::CameraPlacementTerrainRay result;
    double nearest = std::numeric_limits<double>::infinity();
    const auto start = glm::dvec3(toProject * glm::dvec4(from, 1));
    const auto end = glm::dvec3(toProject * glm::dvec4(to, 1));
    for (const auto& layer : layers) {
      if (!layer) continue;
      const auto trace = geometry::TraceTerrainSightline(layer->raster->grid(),
          glm::make_mat4(layer->layer.projectFromSource.data()), start, end);
      result.missingElevation |= trace.firstMissingParameter.has_value();
      if (trace.obstruction && trace.obstruction->rayParameter < nearest) {
        nearest = trace.obstruction->rayParameter;
        const auto kind = layer->layer.terrain->role == util::SiteTerrainRole::Ground
            ? robotics::CameraCoverageObstructionKind::Ground : robotics::CameraCoverageObstructionKind::Surface;
        result.obstruction = robotics::CameraCoverageObstruction{kind,
            glm::dvec3(toSensor * glm::dvec4(trace.obstruction->projectPosition, 1))};
      }
    }
    return result;
  };
}

} // namespace

struct RendererFrontend::CameraPlacementState {
  struct TargetGeometry {
    struct Draw { uint32_t node, triangleCount; };
    std::vector<Draw> draws;
    size_t triangleCount{};
    glm::vec3 minimum, maximum;
  };
  robotics::CameraPlacementRecipe recipe;
  std::optional<robotics::GltfSensorLabelMap> labels;
  ui::CameraPlacementUiState panel;
  std::vector<std::optional<CameraPlacementCandidate>> evaluated;
  std::vector<std::vector<CameraTargetVisibilityResult>> evidence;
  std::vector<uint32_t> objectInstances;
  std::unordered_map<uint32_t, TargetGeometry> targetGeometry;
  uint64_t graphIdentity{}, graphRevision{}, objectRevision{}, materialRevision{};
  uint64_t bimMetadataRevision{}, bimObjectRevision{};
  std::optional<BimDrawFilter> outdoorFilter;
  std::string siteKey;
  std::vector<std::pair<std::string, std::string>> bimTargetKeys;
  std::vector<std::pair<std::shared_ptr<const IfcTerrainRaster>, std::array<double, 16>>> siteRasters;
  uint64_t generation{};
  VkExtent2D extent{};
  bool labelsMatch{};

  void status(std::string message, bool error = false) {
    panel.status = std::move(message);
    panel.statusIsError = error;
  }

  void clearResults() {
    ++generation;
    panel.busy = false;
    evaluated.assign(recipe.candidates.size(), std::nullopt);
    evidence.assign(recipe.candidates.size(), {});
    panel.layoutRows.clear();
    for (auto& candidate : panel.candidates)
      candidate.results.clear();
  }

  void syncCandidates() {
    panel.candidates.clear();
    for (const auto& candidate : recipe.candidates)
      panel.candidates.push_back({.name = candidate.name, .calibration = candidate.settings});
    clearResults();
  }

  void updateTargetChecks() {
    for (auto& target : panel.targets)
      target.selected = std::ranges::binary_search(recipe.targetInstanceIds, target.instanceId);
  }

  void bindOutdoor(const BimManager& bim, const BimDrawFilter& filter) {
    using Key = std::pair<std::string, std::string>;
    std::vector<Key> selected;
    for (const auto id : recipe.targetInstanceIds) {
      if (id > 0 && id <= bimTargetKeys.size()) selected.push_back(bimTargetKeys[id - 1]);
    }
    std::vector<uint32_t> triangleCounts(bim.objectData().size());
    for (const auto& draw : bim.opaqueDrawCommands()) {
      if (draw.objectIndex < triangleCounts.size()) triangleCounts[draw.objectIndex] += draw.indexCount / 3u;
    }
    std::map<Key, std::vector<uint32_t>> objects;
    for (const auto& meta : bim.elementMetadata()) {
      if (meta.geometryKind == BimGeometryKind::Mesh && !meta.guid.empty() && !meta.sourceId.empty() &&
          IfcTerrainLayerKey(meta.sourceId).empty() && meta.objectIndex < triangleCounts.size() &&
          triangleCounts[meta.objectIndex] != 0)
        objects[{std::string(meta.sourceId), std::string(meta.guid)}].push_back(meta.objectIndex);
    }
    bimTargetKeys.clear();
    panel.targets.clear();
    objectInstances.assign(triangleCounts.size(), 0);
    std::vector<uint32_t> rebound;
    for (const auto& [key, slots] : objects) {
      bimTargetKeys.push_back(key);
      const auto instanceId = static_cast<uint32_t>(bimTargetKeys.size());
      const auto meta = bim.metadataForObject(slots.front());
      const auto name = meta && !meta->displayName.empty() ? meta->displayName : std::string_view(key.second);
      const bool checked = std::ranges::find(selected, key) != selected.end();
      panel.targets.push_back({instanceId, std::format("{} · {}", name, key.first), checked});
      if (checked) rebound.push_back(instanceId);
      for (const auto slot : slots) {
        objectInstances[slot] = instanceId;
        if (!checked || !bim.objectMatchesFilter(slot, filter)) continue;
        const auto sphere = bim.objectData()[slot].boundingSphere;
        const glm::vec3 center(sphere);
        const glm::vec3 radius(std::max(0.f, sphere.w));
        auto [target, inserted] = targetGeometry.try_emplace(instanceId,
            TargetGeometry{.minimum = center - radius, .maximum = center + radius});
        target->second.draws.push_back({slot, triangleCounts[slot]});
        target->second.triangleCount += triangleCounts[slot];
        if (!inserted) {
          target->second.minimum = glm::min(target->second.minimum, center - radius);
          target->second.maximum = glm::max(target->second.maximum, center + radius);
        }
      }
    }
    recipe.targetInstanceIds = std::move(rebound);
    labelsMatch = true;
  }
};

void RendererFrontend::drawCameraPlacementWorkspace(const ui::GuiPanelBounds& viewportBounds) {
  if (!subs_.guiManager->cameraPlacementVisible()) {
    if (cameraPlacement_ && (cameraPlacement_->panel.busy || cameraPlacementViewActive())) {
      clearCameraPlacementView();
      if (cameraPlacement_->panel.busy) {
        ++cameraPlacement_->generation;
        cameraPlacement_->panel.busy = false;
        cameraPlacement_->status("Camera evaluation cancelled");
      }
    }
    return;
  }
  if (!cameraPlacement_)
    cameraPlacement_ = std::make_shared<CameraPlacementState>();
  auto& state = *cameraPlacement_;
  auto& panel = state.panel;
  const auto& scene = *subs_.sceneManager;
  const auto& controller = *subs_.sceneController;
  const auto extent = svc_.swapChainManager.extent();
  const auto* bim = subs_.bimManager.get();
  const std::string siteKey(ifcFederationWorkspaceKey());
  const bool outdoor = !siteKey.empty() && bim && bim->hasScene() && bim->modelMetersPerRendererUnit().has_value();
  const bool directGltf = scene.projectSourceInventory() && !scene.hasLinkedScene() &&
      !(subs_.bimManager && subs_.bimManager->hasScene()) && !scene.gaussianSplatAsset();
  if (state.siteKey != (outdoor ? siteKey : std::string{})) {
    clearCameraPlacementView();
    state = CameraPlacementState{};
    if (outdoor) {
      state.siteKey = siteKey;
      state.recipe.outdoor.emplace();
    }
  }
  panel.outdoor = outdoor;
  const auto layers = outdoor ? ifcCameraCoverageLayers() : std::vector<IfcCameraCoverageLayer>{};
  const IfcCameraCoverageLayer* ground = nullptr;
  const IfcCameraCoverageLayer* surface = nullptr;
  panel.terrainLayers.clear();
  if (auto& site = state.recipe.outdoor) {
    decltype(state.siteRasters) rasters;
    for (const auto& layer : layers) {
      const bool isSurface = layer.layer.terrain->role == util::SiteTerrainRole::Surface;
      panel.terrainLayers.push_back({layer.layer.key, layer.layer.name, isSurface});
      rasters.emplace_back(layer.raster, layer.layer.projectFromSource);
      if (!isSurface && site->ground.key.empty()) site->ground = layerReference(layer);
    }
    if (state.siteRasters != rasters) {
      if (panel.busy) clearCameraPlacementView();
      state.clearResults();
      state.siteRasters = std::move(rasters);
    }
    ground = terrainLayer(layers, site->ground.key, util::SiteTerrainRole::Ground);
    if (site->surface) surface = terrainLayer(layers, site->surface->key, util::SiteTerrainRole::Surface);
    if (ground) site->ground = layerReference(*ground);
    if (surface) site->surface = layerReference(*surface);
    panel.groundKey = site->ground.key;
    panel.surfaceKey = site->surface ? site->surface->key : std::string{};
    panel.surfaceDate = site->surfaceDate;
    panel.includeSurface = site->includeSurface;
    panel.cameraBudget = site->cameraBudget;
  }
  panel.cameraView = cameraPlacementViewActive();
  const auto* authoredView = panel.cameraView ? nullptr : renderCameraOverride();
  panel.canAddViewport = (directGltf || outdoor) && !panel.cameraView &&
      (authoredView ? !authoredView->orthographic :
          subs_.cameraController && !subs_.cameraController->isOrthographic() && subs_.cameraController->camera());
  panel.authoredCameras.clear();
  if (directGltf) {
    const auto& source = scene.animationSource();
    for (const auto& camera : subs_.guiManager->gltfAnimationControls().cameras) {
      if (camera.sourceNode >= source.nodes.size()) continue;
      const auto index = source.nodes[camera.sourceNode].camera;
      if (index >= 0 && size_t(index) < source.cameras.size() && source.cameras[index].type == "perspective")
        panel.authoredCameras.push_back({camera.sourceNode, camera.name});
    }
  }

  const auto outdoorFilter = outdoor ? std::optional(cameraPlacementBimFilter()) : std::nullopt;
  const auto publishBindings = [&] {
    state.graphIdentity = sceneGraph_.identity();
    state.graphRevision = sceneGraph_.revision();
    state.objectRevision = controller.objectDataRevision();
    state.materialRevision = scene.materialRevision();
    state.bimMetadataRevision = bim ? bim->metadataRevision() : 0;
    state.bimObjectRevision = bim ? bim->objectDataRevision() : 0;
    state.outdoorFilter = outdoorFilter;
    state.labelsMatch = false;
    state.objectInstances.clear();
    state.targetGeometry.clear();
    if (outdoor) {
      state.bindOutdoor(*bim, *outdoorFilter);
      return;
    }
    if (!state.labels || !directGltf)
      return;
    robotics::validateGltfSensorLabelsSource(*state.labels, cameraGltfSource(), scene.importScale(),
                                            static_cast<uint32_t>(scene.selectedScene()));
    const auto identities = cameraGltfObjectIdentities();
    state.objectInstances.resize(identities.size());
    for (size_t index = 0; index < identities.size(); ++index) {
      if (!identities[index]) continue;
      const auto* label = robotics::findGltfSensorInstance(*state.labels, *identities[index]);
      if (!label) continue;
      state.objectInstances[index] = label->instanceId;
      if (std::ranges::binary_search(state.recipe.targetInstanceIds, label->instanceId)) {
        const auto node = controller.canonicalNodeIndexForObject(static_cast<uint32_t>(index));
        const auto primitive = sceneGraph_.getNode(node)->primitiveIndex;
        const auto& ranges = scene.primitiveRanges();
        const auto triangleCount = primitive < ranges.size() ? ranges[primitive].indexCount / 3u : 0u;
        const auto sphere = controller.objectData()[index].boundingSphere;
        const glm::vec3 center{sphere};
        const glm::vec3 radius{std::max(0.0f, sphere.w)};
        const auto minimum = center - radius;
        const auto maximum = center + radius;
        auto [target, inserted] = state.targetGeometry.try_emplace(label->instanceId,
            CameraPlacementState::TargetGeometry{.minimum = minimum, .maximum = maximum});
        target->second.draws.push_back({node, triangleCount});
        target->second.triangleCount += triangleCount;
        if (!inserted) {
          target->second.minimum = glm::min(target->second.minimum, minimum);
          target->second.maximum = glm::max(target->second.maximum, maximum);
        }
      }
    }
    state.labelsMatch = true;
  };

  const bool visibilityChanged = state.outdoorFilter != outdoorFilter;
  if (state.graphIdentity != sceneGraph_.identity() || state.graphRevision != sceneGraph_.revision() ||
      state.objectRevision != controller.objectDataRevision() || state.materialRevision != scene.materialRevision() ||
      visibilityChanged ||
      (outdoor && (state.bimMetadataRevision != bim->metadataRevision() || state.bimObjectRevision != bim->objectDataRevision()))) {
    const bool reportVisibilityChange = visibilityChanged && (panel.busy ||
        std::ranges::any_of(state.evaluated, [](const auto& candidate) { return candidate.has_value(); }));
    if (panel.busy) clearCameraPlacementView();
    state.clearResults();
    try {
      publishBindings();
      if (reportVisibilityChange)
        state.status("BIM visibility changed. Evaluate the cameras again.");
    } catch (const std::exception& error) {
      state.status(error.what(), true);
    }
  }
  if (state.extent.width != extent.width || state.extent.height != extent.height) {
    state.extent = extent;
    if (std::ranges::any_of(state.evaluated, [](const auto& candidate) { return candidate.has_value(); }))
      state.status("Framebuffer resized. Evaluate the cameras on the new pixel grid.");
    state.clearResults();
  }
  const bool readyOutdoor = outdoor && ground && (!state.recipe.outdoor->includeSurface ||
      (surface && robotics::isCameraPlacementSurfaceDate(state.recipe.outdoor->surfaceDate)));
  panel.canEvaluate = (directGltf || readyOutdoor) && state.labelsMatch && !state.recipe.targetInstanceIds.empty() &&
      panel.activeCandidate && *panel.activeCandidate < state.recipe.candidates.size();
  panel.canOptimize = outdoor && !state.recipe.targetInstanceIds.empty() && !state.evidence.empty() &&
      std::ranges::all_of(state.evidence, [&](const auto& row) { return row.size() == state.recipe.targetInstanceIds.size(); });

  const auto activeCandidate = [&]() -> const CameraPlacementCandidate& {
    if (!panel.activeCandidate)
      throw std::runtime_error("Select a camera candidate");
    return state.recipe.candidates.at(*panel.activeCandidate);
  };
  const auto effectiveCandidate = [&] {
    auto candidate = activeCandidate();
    candidate.settings = robotics::fitCameraPlacementCalibration(candidate.settings, extent.width, extent.height);
    return candidate;
  };
  const auto setView = [&] {
    const auto candidate = effectiveCandidate();
    try {
      setCameraPlacementView(candidate.settings, candidate.frame, outdoor);
    } catch (...) {
      clearCameraPlacementView();
      throw;
    }
    panel.cameraView = true;
  };

  const auto updateLabels = [&](const std::filesystem::path& path, std::string_view requiredDigest,
                                const std::vector<uint32_t>& requiredTargets) {
    if (!directGltf)
      throw std::runtime_error("Open a directly loaded glTF or GLB assembly first");
    auto labels = robotics::readGltfSensorLabels(path);
    robotics::validateGltfSensorLabelsSource(labels, cameraGltfSource(), scene.importScale(),
                                            static_cast<uint32_t>(scene.selectedScene()));
    const auto digest = labelMapDigest(labels);
    if (!requiredDigest.empty() && requiredDigest != digest)
      throw std::runtime_error("The label mapping changed since this camera recipe was saved");

    std::unordered_map<uint32_t, std::string_view> classes;
    for (const auto& labelClass : labels.classes) classes.emplace(labelClass.semanticId, labelClass.name);
    std::vector<ui::CameraPlacementUiTarget> targets;
    const auto& authored = scene.animationSource().nodes;
    for (const auto& label : labels.instances) {
      const auto& identity = label.source;
      const auto name = identity.nodeIndex < authored.size() ? authored[identity.nodeIndex].name : std::string{};
      const auto instance = identity.instanceIndex ? std::format(" / row {}", *identity.instanceIndex) : std::string{};
      targets.push_back({label.instanceId,
          std::format("{} · {} (node {}{})", name.empty() ? "Part" : name,
                      classes.at(label.semanticId), identity.nodeIndex, instance), false});
    }
    for (const auto id : requiredTargets) {
      if (std::ranges::find(targets, id, &ui::CameraPlacementUiTarget::instanceId) == targets.end())
        throw std::runtime_error(std::format("Target instance {} is missing from the label mapping", id));
    }

    clearCameraPlacementView();
    state.labels = std::move(labels);
    state.recipe.labelPath = std::filesystem::absolute(path).lexically_normal();
    state.recipe.labelSha256 = digest;
    state.recipe.targetInstanceIds = requiredTargets;
    std::ranges::sort(state.recipe.targetInstanceIds);
    panel.targets = std::move(targets);
    state.updateTargetChecks();
    state.clearResults();
    refreshSceneObjectData();
    publishBindings();
  };

  const auto evaluate = [&] {
    auto candidate = effectiveCandidate();
    if (!panel.canEvaluate)
      throw std::runtime_error(outdoor ? "Select an available DTM, set the surface date if used, and choose a target"
                                       : "Load the matching labels and select at least one target");
    robotics::CameraPlacementTerrainQuery query;
    if (outdoor) {
      const auto useSurface = state.recipe.outdoor->includeSurface;
      query = terrainQuery(*ground, useSurface ? std::optional(*surface) : std::nullopt);
    }
    refreshSceneObjectData();
    publishBindings();
    const auto candidateIndex = panel.activeCandidate.value();

    const auto targetIds = state.recipe.targetInstanceIds;
    std::unordered_map<uint32_t, uint32_t> targetIndices;
    for (uint32_t index = 0; index < targetIds.size(); ++index)
      targetIndices.emplace(targetIds[index], index);
    std::vector<uint32_t> slotTargets(state.objectInstances.size(), kUntrackedTarget);
    for (size_t index = 0; index < state.objectInstances.size(); ++index) {
      const auto found = targetIndices.find(state.objectInstances[index]);
      if (found != targetIndices.end()) slotTargets[index] = found->second;
    }
    const auto identity = state.graphIdentity;
    const auto revision = state.graphRevision;
    const auto objects = state.objectRevision;
    const auto materials = state.materialRevision;
    const auto bimMetadata = state.bimMetadataRevision;
    const auto bimObjects = state.bimObjectRevision;
    const auto scale = outdoor ? bimViewpointMetresPerRendererUnit() : 1.0;
    const auto generation = ++state.generation;
    const auto settings = candidate.settings;
    const auto frame = candidate.frame;
    requestCameraPlacementReadback(settings, frame,
        [this, weak = std::weak_ptr<CameraPlacementState>(cameraPlacement_), generation, candidateIndex,
         identity, revision, objects, materials, bimMetadata, bimObjects, scale, outdoor, outdoorFilter,
         query = std::move(query), candidate = std::move(candidate), targetIds,
         slotTargets = std::move(slotTargets)](
            std::span<const SceneDataCapturePixel> pixels, std::string_view error) {
      const auto review = weak.lock();
      if (!review || review->generation != generation) return;
      review->panel.busy = false;
      if (!error.empty()) {
        review->status(std::string(error), true);
        return;
      }
      if (sceneGraph_.identity() != identity || sceneGraph_.revision() != revision ||
          subs_.sceneController->objectDataRevision() != objects || subs_.sceneManager->materialRevision() != materials ||
          (outdoor && (!subs_.bimManager || subs_.bimManager->metadataRevision() != bimMetadata ||
                       subs_.bimManager->objectDataRevision() != bimObjects))) {
        review->status("Scene changed during camera evaluation. Evaluate the camera again.", true);
        return;
      }
      if (outdoorFilter && cameraPlacementBimFilter() != *outdoorFilter) {
        review->status("BIM visibility changed during camera evaluation. Evaluate the cameras again.", true);
        return;
      }
      try {
        std::vector<uint64_t> visible(targetIds.size());
        std::vector<float> depth;
        std::vector<uint32_t> instanceIds;
        depth.reserve(pixels.size());
        if (outdoor) instanceIds.resize(pixels.size());
        for (size_t sample = 0; sample < pixels.size(); ++sample) {
          const auto& pixel = pixels[sample];
          depth.push_back(pixel.depth);
          if (outdoor && (pixel.objectId & 0xc0000000u) != 0x80000000u) continue;
          const auto id = pixel.objectId & 0x3fffffffu;
          if (id == 0 || id > slotTargets.size()) continue;
          const auto target = slotTargets[id - 1];
          if (target == kUntrackedTarget) continue;
          ++visible[target];
          if (outdoor) instanceIds[sample] = targetIds[target];
        }
        std::vector<ui::CameraPlacementUiResult> rows;
        std::vector<CameraTargetVisibilityResult> evidenceRows;
        const auto toRep103 = robotics::rendererToRosTransform(scale);
        for (size_t index = 0; index < targetIds.size(); ++index) {
          std::vector<PlacementTriangle> triangles;
          const auto geometry = review->targetGeometry.find(targetIds[index]);
          if ((outdoor || visible[index] == 0) && geometry != review->targetGeometry.end()) {
            if (geometry->second.triangleCount > robotics::kCameraPlacementMaxTargetTriangles) {
              evidenceRows.push_back({.analysisLimited = true});
              rows.push_back(placementResult(targetIds[index], evidenceRows.back()));
              continue;
            }
            triangles.reserve(geometry->second.triangleCount);
            for (const auto& draw : geometry->second.draws) {
              for (uint32_t ordinal = 0; ordinal < draw.triangleCount; ++ordinal) {
                const auto face = outdoor ? subs_.bimManager->measurementSourceFace(draw.node, ordinal)
                                          : subs_.sceneController->measurementSourceFace(draw.node, ordinal);
                if (!face) continue;
                PlacementTriangle triangle;
                for (size_t corner = 0; corner < 3; ++corner)
                  triangle[corner] = glm::dvec3(toRep103 * glm::dvec4(face->worldPositions[corner], 1.0));
                triangles.push_back(triangle);
              }
            }
            if (triangles.size() != geometry->second.triangleCount) triangles.clear();
          }
          auto evidence = outdoor ? robotics::analyzeOutdoorCameraTargetVisibility(candidate, triangles, depth,
                  instanceIds, targetIds[index], query)
              : robotics::analyzeCameraTargetVisibility(candidate, triangles, depth, visible[index]);
          rows.push_back(placementResult(targetIds[index], evidence));
          evidenceRows.push_back(std::move(evidence));
        }
        review->panel.candidates.at(candidateIndex).results = std::move(rows);
        review->evaluated.at(candidateIndex) = candidate;
        review->evidence.at(candidateIndex) = std::move(evidenceRows);
        review->panel.layoutRows.clear();
        review->status(std::format("{} evaluated at {} × {}", candidate.name,
                                  candidate.settings.width, candidate.settings.height));
      } catch (const std::exception& issue) {
        review->status(issue.what(), true);
      }
    }, outdoorFilter ? &*outdoorFilter : nullptr);
    panel.busy = true;
    panel.cameraView = true;
    state.status("Evaluating camera visibility…");
  };

  if (const auto action = subs_.guiManager->drawCameraPlacementWindow(viewportBounds, panel)) {
    using Kind = ui::CameraPlacementUiActionKind;
    try {
      switch (action->kind) {
        case Kind::LoadLabels:
          updateLabels(util::pathFromUtf8(action->path), {}, {});
          state.status("Label mapping loaded");
          break;
        case Kind::LoadRecipe: {
          auto recipe = robotics::loadCameraPlacementRecipe(util::pathFromUtf8(action->path));
          if (recipe.outdoor) {
            if (!outdoor) throw std::runtime_error("Open the matching IFC site workspace first");
            const auto path = ifcCameraCoverageWorkspacePath();
            if (util::FingerprintFileContent(path) != recipe.outdoor->workspaceFingerprint)
              throw std::runtime_error("The IFC workspace differs from the saved camera recipe");
            const auto checkLayer = [&](const auto& reference, util::SiteTerrainRole role) {
              const auto* layer = terrainLayer(layers, reference.key, role);
              if (!layer || layer->layer.fingerprint != reference.fingerprint)
                throw std::runtime_error("A terrain layer is unavailable or differs from the saved camera recipe");
            };
            checkLayer(recipe.outdoor->ground, util::SiteTerrainRole::Ground);
            if (recipe.outdoor->surface) checkLayer(*recipe.outdoor->surface, util::SiteTerrainRole::Surface);
            for (const auto id : recipe.targetInstanceIds) {
              if (id == 0 || id > state.bimTargetKeys.size())
                throw std::runtime_error("An IFC target is unavailable in the active workspace");
            }
            recipe.outdoor->workspacePath = path;
            clearCameraPlacementView();
          } else {
            updateLabels(recipe.labelPath, recipe.labelSha256, recipe.targetInstanceIds);
          }
          state.recipe = std::move(recipe);
          state.syncCandidates();
          if (outdoor) publishBindings();
          panel.activeCandidate = state.recipe.candidates.empty() ? std::nullopt : std::optional<size_t>{0};
          state.status("Camera recipe loaded");
          break;
        }
        case Kind::SaveRecipe: {
          if (outdoor) {
            if (!ground || (state.recipe.outdoor->surface && !surface))
              throw std::runtime_error("Choose available terrain layers before saving the camera recipe");
            const auto path = ifcCameraCoverageWorkspacePath();
            state.recipe.outdoor->workspacePath = path;
            state.recipe.outdoor->workspaceFingerprint = util::FingerprintFileContent(path);
          }
          robotics::writeCameraPlacementRecipe(util::pathFromUtf8(action->path), state.recipe);
          state.status("Camera recipe saved");
          break;
        }
        case Kind::ExportSensorSpec: {
          const auto& evaluated = state.evaluated.at(panel.activeCandidate.value());
          robotics::writeCameraPlacementSensorSpec(util::pathFromUtf8(action->path),
                                                   evaluated ? *evaluated : effectiveCandidate());
          state.status("Calibrated sensor specification saved");
          break;
        }
        case Kind::AddViewportCamera:
        case Kind::AddAuthoredCamera: {
          if (state.recipe.candidates.size() >= robotics::kCameraPlacementMaxCandidates)
            throw std::runtime_error("The camera recipe has reached its candidate limit");
          CameraPlacementCandidate candidate;
          if (action->kind == Kind::AddAuthoredCamera) {
            const auto& source = scene.animationSource();
            const auto camera = geometry::gltf::EvaluateAnimatedCamera(source, sceneGraph_, action->sourceNode,
                                                                        float(extent.width) / float(extent.height));
            if (!camera || camera->orthographic)
              throw std::runtime_error("Select an active perspective glTF camera");
            const auto& node = source.nodes.at(action->sourceNode);
            const auto name = node.name.empty() || node.name.size() > 250 ? "Authored camera" : node.name;
            candidate = placementFromCamera(name, extent,
                camera->view, camera->projection, camera->nearPlane, camera->farPlane);
          } else {
            if (!panel.canAddViewport)
              throw std::runtime_error("Switch the viewport to perspective before adding it as a candidate");
            const auto scale = outdoor ? bimViewpointMetresPerRendererUnit() : 1.0;
            if (authoredView) {
              candidate = placementFromCamera("Viewport camera", extent, authoredView->view, authoredView->projection,
                                                authoredView->nearPlane, authoredView->farPlane, scale);
            } else {
              const auto* camera = dynamic_cast<const container::scene::PerspectiveCamera*>(subs_.cameraController->camera());
              if (!camera) throw std::runtime_error("The viewport has no perspective camera");
              candidate = placementFromCamera("Viewport camera", extent, camera->viewMatrix(),
                  camera->projectionMatrix(float(extent.width) / float(extent.height)), camera->nearPlane(), camera->farPlane(), scale);
            }
          }
          const auto baseName = candidate.name;
          for (size_t suffix = 2; std::ranges::find(state.recipe.candidates, candidate.name,
                                                   &CameraPlacementCandidate::name) != state.recipe.candidates.end(); ++suffix)
            candidate.name = std::format("{} {}", baseName, suffix);
          clearCameraPlacementView();
          panel.candidates.push_back({.name = candidate.name, .calibration = candidate.settings});
          state.recipe.candidates.push_back(std::move(candidate));
          state.evaluated.emplace_back();
          state.evidence.emplace_back();
          panel.layoutRows.clear();
          panel.activeCandidate = state.recipe.candidates.size() - 1;
          state.status("Camera candidate added");
          break;
        }
        case Kind::RemoveCamera:
          clearCameraPlacementView();
          state.recipe.candidates.erase(state.recipe.candidates.begin() + action->candidateIndex);
          panel.candidates.erase(panel.candidates.begin() + action->candidateIndex);
          state.evaluated.erase(state.evaluated.begin() + action->candidateIndex);
          state.evidence.erase(state.evidence.begin() + action->candidateIndex);
          panel.layoutRows.clear();
          panel.activeCandidate = state.recipe.candidates.empty() ? std::nullopt :
              std::optional{std::min(action->candidateIndex, state.recipe.candidates.size() - 1)};
          state.status("Camera candidate removed");
          break;
        case Kind::SelectCamera:
          panel.activeCandidate = action->candidateIndex;
          if (panel.cameraView) setView();
          break;
        case Kind::ToggleTarget: {
          auto& targets = state.recipe.targetInstanceIds;
          const auto position = std::ranges::lower_bound(targets, action->instanceId);
          if (position != targets.end() && *position == action->instanceId) {
            targets.erase(position);
          } else {
            if (targets.size() >= robotics::kCameraPlacementMaxTargets)
              throw std::runtime_error("The camera recipe has reached its target limit");
            targets.insert(position, action->instanceId);
          }
          state.updateTargetChecks();
          state.clearResults();
          publishBindings();
          break;
        }
        case Kind::Evaluate: evaluate(); break;
        case Kind::OverviewView: clearCameraPlacementView(); break;
        case Kind::CameraView: setView(); break;
        case Kind::SelectGround: {
          const auto* layer = terrainLayer(layers, action->path, util::SiteTerrainRole::Ground);
          if (!outdoor || !layer) throw std::runtime_error("Choose a registered ground DTM with a verified datum");
          state.recipe.outdoor->ground = layerReference(*layer);
          state.clearResults();
          break;
        }
        case Kind::SelectSurface: {
          if (!outdoor) throw std::runtime_error("Open an IFC site workspace first");
          auto& site = *state.recipe.outdoor;
          if (action->path.empty()) {
            site.surface.reset();
            site.includeSurface = false;
          } else {
            const auto* layer = terrainLayer(layers, action->path, util::SiteTerrainRole::Surface);
            if (!layer) throw std::runtime_error("Choose a registered surface DSM with a verified datum");
            site.surface = layerReference(*layer);
          }
          site.surfaceDate.clear();
          state.clearResults();
          break;
        }
        case Kind::SetSurfaceDate:
          if (!outdoor || !state.recipe.outdoor->surface || !robotics::isCameraPlacementSurfaceDate(action->path))
            throw std::runtime_error("Enter the selected DSM's acquisition date as YYYY, YYYY-MM or YYYY-MM-DD");
          state.recipe.outdoor->surfaceDate = action->path;
          state.clearResults();
          break;
        case Kind::SetIncludeSurface:
          if (!outdoor || (action->enabled && (!surface ||
              !robotics::isCameraPlacementSurfaceDate(state.recipe.outdoor->surfaceDate))))
            throw std::runtime_error("Choose and date a registered DSM before including surface coverage");
          state.recipe.outdoor->includeSurface = action->enabled;
          state.clearResults();
          break;
        case Kind::SetCameraBudget:
          if (!outdoor || action->cameraBudget == 0 || action->cameraBudget > robotics::kCameraPlacementMaxCandidates)
            throw std::runtime_error("Enter a valid camera budget");
          state.recipe.outdoor->cameraBudget = static_cast<uint32_t>(action->cameraBudget);
          panel.layoutRows.clear();
          break;
        case Kind::Optimize: {
          if (!panel.canOptimize) throw std::runtime_error("Evaluate each camera in the selected terrain scenario first");
          std::vector<robotics::CameraPlacementCoverageTarget> targets;
          for (const auto id : state.recipe.targetInstanceIds) targets.push_back({id});
          std::vector<CameraTargetVisibilityResult> evidence;
          for (const auto& row : state.evidence) evidence.insert(evidence.end(), row.begin(), row.end());
          const auto budget = std::min<size_t>(state.recipe.outdoor->cameraBudget, state.recipe.candidates.size());
          const auto layout = robotics::selectCameraPlacementLayout(targets, evidence, state.evidence.size(), budget);
          panel.layoutRows.clear();
          for (const auto& step : layout.steps) {
            panel.layoutRows.push_back(std::format("{} · {} new targets", state.recipe.candidates[step.candidateIndex].name,
                step.newlyCoveredTargetIds.size()));
          }
          for (const auto id : layout.uncoveredTargetIds) {
            const auto target = std::ranges::find(panel.targets, id, &ui::CameraPlacementUiTarget::instanceId);
            if (target != panel.targets.end()) panel.layoutRows.push_back(std::format("Uncovered · {}", target->name));
          }
          state.status(std::format("Selected {} cameras covering {} of {} targets", layout.steps.size(),
              targets.size() - layout.uncoveredTargetIds.size(), targets.size()));
          break;
        }
        case Kind::EditCalibration: {
          auto& candidate = state.recipe.candidates.at(action->candidateIndex);
          robotics::validateSensorCameraSettings(action->calibration);
          if (action->name.empty() || action->name.size() > 256)
            throw std::runtime_error("Enter a camera name between 1 and 256 bytes");
          const auto existing = std::ranges::find(state.recipe.candidates, action->name, &CameraPlacementCandidate::name);
          if (existing != state.recipe.candidates.end() && &*existing != &candidate)
            throw std::runtime_error("Use a unique name for each camera");
          candidate.name = action->name;
          candidate.settings = action->calibration;
          panel.candidates.at(action->candidateIndex) = {.name = candidate.name, .calibration = candidate.settings};
          state.evaluated.at(action->candidateIndex).reset();
          state.evidence.at(action->candidateIndex).clear();
          panel.layoutRows.clear();
          if (panel.cameraView) setView();
          state.status("Camera calibration updated");
          break;
        }
      }
    } catch (const std::exception& error) {
      state.status(error.what(), true);
    }
  }

  if (cameraPlacementViewActive() || (!directGltf && !outdoor) || !subs_.guiManager->cameraPlacementVisible() ||
      viewportBounds.size.x <= 0 || viewportBounds.size.y <= 0)
    return;
  auto* viewport = ImGui::GetMainViewport();
  if (!viewport || viewport->Size.x <= 0 || viewport->Size.y <= 0) return;
  const glm::dvec2 pixels(viewport->Size.x, viewport->Size.y);
  refreshCameraData();
  const glm::dmat4 viewProjection(buffers_.cameraData.unjitteredViewProj);
  const auto fromRep103 = glm::inverse(robotics::rendererToRosTransform(outdoor ? bimViewpointMetresPerRendererUnit() : 1.0));
  const auto screen = [&](glm::dvec2 point) {
    return ImVec2(viewport->Pos.x + float(point.x), viewport->Pos.y + float(point.y));
  };
  auto* draw = ImGui::GetBackgroundDrawList(viewport);
  draw->PushClipRect({viewportBounds.position.x, viewportBounds.position.y},
      {viewportBounds.position.x + viewportBounds.size.x, viewportBounds.position.y + viewportBounds.size.y}, true);
  const auto drawLine = [&](glm::dvec3 a, glm::dvec3 b, ImU32 shade, float thickness) {
    if (const auto segment = ProjectMeasurementSegment(viewProjection, pixels, a, b))
      draw->AddLine(screen((*segment)[0].screenPixels), screen((*segment)[1].screenPixels), shade, thickness);
  };
  constexpr auto selectionColor = IM_COL32(250, 188, 104, 235);
  for (const auto& [id, geometry] : state.targetGeometry) {
    const auto& minimum = geometry.minimum;
    const auto& maximum = geometry.maximum;
    for (uint32_t index = 0; index < 8; ++index) {
      const auto corner = [&](uint32_t mask) {
        return glm::dvec3(mask & 1 ? maximum.x : minimum.x, mask & 2 ? maximum.y : minimum.y,
                          mask & 4 ? maximum.z : minimum.z);
      };
      for (uint32_t bit : {1u, 2u, 4u})
        if (!(index & bit)) drawLine(corner(index), corner(index | bit), selectionColor, 1.25f);
    }
    if (const auto point = ProjectMeasurementPoint(viewProjection, pixels, (glm::dvec3(minimum) + glm::dvec3(maximum)) * 0.5))
      draw->AddText(screen(point->screenPixels), selectionColor, std::format("Target {}", id).c_str());
  }
  for (size_t index = 0; index < state.recipe.candidates.size(); ++index) {
    const auto& candidate = state.recipe.candidates[index];
    const auto& lens = candidate.settings;
    const auto active = panel.activeCandidate == index;
    const auto color = active ? IM_COL32(108, 199, 255, 255) : IM_COL32(149, 170, 196, 197);
    const auto thickness = active ? 2.0f : 1.2f;
    try {
      const auto corners = robotics::twinFrustumCorners({lens.width, lens.height, lens.fx, lens.fy, lens.cx, lens.cy,
          lens.nearMeters, lens.farMeters, candidate.frame.worldFromCamera});
      const auto rendererPoint = [&](size_t corner) { return glm::dvec3(fromRep103 * glm::dvec4(corners[corner], 1.0)); };
      for (size_t corner = 0; corner < 4; ++corner) {
        const size_t next = (corner + 1) % 4;
        drawLine(rendererPoint(corner), rendererPoint(next), color, thickness);
        drawLine(rendererPoint(4 + corner), rendererPoint(4 + next), color, thickness);
        drawLine(rendererPoint(corner), rendererPoint(4 + corner), color, thickness);
      }
      const auto origin = glm::dvec3(fromRep103 * candidate.frame.worldFromCamera[3]);
      if (const auto point = ProjectMeasurementPoint(viewProjection, pixels, origin)) {
        const auto marker = screen(point->screenPixels);
        draw->AddCircleFilled(marker, active ? 5.0f : 3.0f, color);
        draw->AddText({marker.x + 8.0f, marker.y - 12.0f}, color, candidate.name.c_str());
      }
    } catch (const std::invalid_argument&) {
      // The sensor validator already bounds the candidate. A frustum that the
      // overlay cannot represent is skipped while its calibration stays available.
    }
  }
  draw->PopClipRect();
}

} // namespace container::renderer
