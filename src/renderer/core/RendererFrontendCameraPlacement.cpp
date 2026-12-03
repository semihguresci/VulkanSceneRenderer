#include "Container/renderer/core/RendererFrontend.h"

#include "Container/geometry/GltfAnimationRuntime.h"
#include "Container/renderer/bim/BimManager.h"
#include "Container/renderer/bim/BimMeasurementSnapping.h"
#include "Container/renderer/core/IfcCameraCoverage.h"
#include "Container/renderer/core/IfcTerrainLayer.h"
#include "Container/renderer/core/SceneDataCapture.h"
#include "Container/renderer/scene/CameraController.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/robotics/CameraLayout.h"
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
#include <chrono>
#include <cctype>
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
using robotics::CameraPlacementTargetRequirement;
using robotics::CameraTargetVisibility;
using robotics::CameraTargetVisibilityResult;
using PlacementTriangle = std::array<glm::dvec3, 3>;

constexpr uint32_t kUntrackedTarget = std::numeric_limits<uint32_t>::max();

std::string labelMapDigest(const robotics::GltfSensorLabelMap& labels) {
  const auto canonical = robotics::serializeGltfSensorLabelManifest(labels);
  return util::FingerprintContent({reinterpret_cast<const unsigned char*>(canonical.data()), canonical.size()}).digest;
}

bool isIfcPath(const std::filesystem::path& path) {
  auto extension = path.extension().string();
  std::ranges::transform(extension, extension.begin(), [](unsigned char ch) {
    return static_cast<char>(std::tolower(ch));
  });
  return extension == ".ifc";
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

CameraPlacementCandidate RendererFrontend::viewportCameraPlacement(VkExtent2D extent,
    double metresPerRendererUnit) const {
  if (!extent.width || !extent.height)
    throw std::invalid_argument("Set a positive camera image width and height");
  if (const auto* authored = renderCameraOverride()) {
    if (authored->orthographic) throw std::runtime_error("Choose a perspective viewport camera");
    return placementFromCamera("Viewport camera", extent, authored->view, authored->projection,
                               authored->nearPlane, authored->farPlane, metresPerRendererUnit);
  }
  const auto* camera = subs_.cameraController
      ? dynamic_cast<const scene::PerspectiveCamera*>(subs_.cameraController->camera()) : nullptr;
  if (!camera) throw std::runtime_error("Choose a perspective viewport camera");
  return placementFromCamera("Viewport camera", extent, camera->viewMatrix(),
      camera->projectionMatrix(float(extent.width) / float(extent.height)),
      camera->nearPlane(), camera->farPlane(), metresPerRendererUnit);
}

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
  std::vector<std::vector<robotics::CameraLayoutCameraEvidence>> layoutEvidence;
  std::unordered_map<uint32_t, std::vector<robotics::CameraLayoutSurfaceSample>> layoutSamples;
  std::vector<double> evaluationSeconds;
  robotics::CameraLayoutSelection layout;
  bool evaluateAll{};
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

  void clearLayout() {
    layout = {};
    panel.layoutRows.clear();
  }

  void clearResults() {
    ++generation;
    panel.busy = false;
    evaluated.assign(recipe.candidates.size(), std::nullopt);
    evidence.assign(recipe.candidates.size(), {});
    layoutEvidence.assign(recipe.candidates.size(), {});
    layoutSamples.clear();
    evaluationSeconds.assign(recipe.candidates.size(), 0.0);
    evaluateAll = false;
    clearLayout();
    for (auto& candidate : panel.candidates)
      candidate.results.clear();
  }

  void syncCandidates() {
    panel.candidates.clear();
    for (const auto& candidate : recipe.candidates)
      panel.candidates.push_back({.name = candidate.name, .calibration = candidate.settings,
                                  .includedInLayout = candidate.includedInLayout});
    clearResults();
  }

  void updateTargetChecks() {
    for (auto& target : panel.targets) {
      target.selected = std::ranges::binary_search(recipe.targetInstanceIds, target.instanceId);
      if (!recipe.bimLayout) continue;
      const auto rule = std::ranges::find(recipe.bimLayout->targets, target.instanceId,
                                          &CameraPlacementTargetRequirement::instanceId);
      if (rule == recipe.bimLayout->targets.end()) continue;
      target.weight = rule->weight;
      target.minimumPixelsPerMetre = rule->minimumPixelsPerMetre;
      target.requiredViews = rule->requiredViews;
      target.requiredFraction = rule->requiredFraction;
    }
  }

  void bindBim(const BimManager& bim, const BimDrawFilter& filter) {
    using Key = std::pair<std::string, std::string>;
    std::map<Key, CameraPlacementTargetRequirement> selected;
    for (const auto id : recipe.targetInstanceIds) {
      if (id == 0 || id > bimTargetKeys.size()) continue;
      CameraPlacementTargetRequirement requirement{.instanceId = id};
      if (recipe.bimLayout) {
        const auto rule = std::ranges::find(recipe.bimLayout->targets, id, &CameraPlacementTargetRequirement::instanceId);
        if (rule != recipe.bimLayout->targets.end()) requirement = *rule;
      }
      selected.emplace(bimTargetKeys[id - 1], requirement);
    }
    std::vector<uint32_t> triangleCounts(bim.objectData().size());
    for (const auto& draw : bim.opaqueDrawCommands()) {
      if (draw.objectIndex < triangleCounts.size()) triangleCounts[draw.objectIndex] += draw.indexCount / 3u;
    }
    std::map<Key, std::vector<uint32_t>> objects;
    for (const auto& meta : bim.elementMetadata()) {
      if (meta.geometryKind == BimGeometryKind::Mesh && !meta.guid.empty() &&
          IfcTerrainLayerKey(meta.sourceId).empty() && meta.objectIndex < triangleCounts.size() &&
          triangleCounts[meta.objectIndex] != 0)
        objects[{std::string(meta.sourceId), std::string(meta.guid)}].push_back(meta.objectIndex);
    }
    bimTargetKeys.clear();
    panel.targets.clear();
    objectInstances.assign(triangleCounts.size(), 0);
    std::vector<uint32_t> rebound;
    std::vector<CameraPlacementTargetRequirement> requirements;
    for (const auto& [key, slots] : objects) {
      bimTargetKeys.push_back(key);
      const auto instanceId = static_cast<uint32_t>(bimTargetKeys.size());
      const auto meta = bim.metadataForObject(slots.front());
      const auto name = meta && !meta->displayName.empty() ? meta->displayName : std::string_view(key.second);
      const auto selection = selected.find(key);
      const bool checked = selection != selected.end();
      panel.targets.push_back({instanceId, key.first.empty() || !bim.loadedSourcePath().empty()
          ? std::string(name) : std::format("{} · {}", name, key.first), checked});
      if (checked) {
        rebound.push_back(instanceId);
        auto requirement = selection->second;
        requirement.instanceId = instanceId;
        requirements.push_back(requirement);
      }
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
    if (recipe.bimLayout) recipe.bimLayout->targets = std::move(requirements);
    updateTargetChecks();
    labelsMatch = true;
  }
};

void RendererFrontend::drawCameraPlacementWorkspace(const ui::GuiPanelBounds& viewportBounds) {
  if (!subs_.guiManager->cameraPlacementVisible()) {
    if (cameraPlacement_) {
      if (cameraPlacement_->panel.busy || cameraPlacement_->evaluateAll || cameraPlacementViewActive())
        clearCameraPlacementView();
      if (cameraPlacement_->panel.busy || cameraPlacement_->evaluateAll) {
        ++cameraPlacement_->generation;
        cameraPlacement_->panel.busy = false;
        cameraPlacement_->evaluateAll = false;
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
  const auto directPath = bim && siteKey.empty() ? bim->loadedSourcePath() : std::filesystem::path{};
  const bool metricBim = bim && bim->hasScene() && bim->modelMetersPerRendererUnit().has_value() &&
      (!siteKey.empty() || isIfcPath(directPath));
  const auto sourceKey = metricBim ? (siteKey.empty() ? util::pathToUtf8(directPath) : siteKey) : std::string{};
  const auto layers = metricBim && !siteKey.empty() ? ifcCameraCoverageLayers() : std::vector<IfcCameraCoverageLayer>{};
  const bool hasGround = std::ranges::any_of(layers, [](const auto& layer) {
    return layer.layer.terrain->role == util::SiteTerrainRole::Ground;
  });
  const bool directGltf = scene.projectSourceInventory() && !scene.hasLinkedScene() &&
      !(subs_.bimManager && subs_.bimManager->hasScene()) && !scene.gaussianSplatAsset();
  if (state.siteKey != sourceKey) {
    clearCameraPlacementView();
    state = CameraPlacementState{};
    state.siteKey = sourceKey;
    if (metricBim && !hasGround) state.recipe.bimLayout.emplace();
  }
  if (hasGround && !state.recipe.outdoor) {
    state.recipe.outdoor.emplace();
    if (state.recipe.bimLayout) state.recipe.outdoor->cameraBudget = state.recipe.bimLayout->cameraBudget;
    state.clearResults();
  }
  const bool outdoor = state.recipe.outdoor.has_value();
  const bool weighted = state.recipe.bimLayout.has_value();
  panel.bim = metricBim;
  panel.outdoor = outdoor;
  panel.weightedLayout = weighted;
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
  if (weighted) panel.cameraBudget = state.recipe.bimLayout->cameraBudget;
  panel.cameraView = cameraPlacementViewActive();
  const auto* authoredView = panel.cameraView ? nullptr : renderCameraOverride();
  panel.canAddViewport = (directGltf || metricBim) && !panel.cameraView &&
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

  const auto bimFilter = metricBim ? std::optional(cameraPlacementBimFilter()) : std::nullopt;
  const auto publishBindings = [&] {
    state.graphIdentity = sceneGraph_.identity();
    state.graphRevision = sceneGraph_.revision();
    state.objectRevision = controller.objectDataRevision();
    state.materialRevision = scene.materialRevision();
    state.bimMetadataRevision = bim ? bim->metadataRevision() : 0;
    state.bimObjectRevision = bim ? bim->objectDataRevision() : 0;
    state.outdoorFilter = bimFilter;
    state.labelsMatch = false;
    state.objectInstances.clear();
    state.targetGeometry.clear();
    if (metricBim) {
      state.bindBim(*bim, *bimFilter);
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

  const bool visibilityChanged = state.outdoorFilter != bimFilter;
  if (state.graphIdentity != sceneGraph_.identity() || state.graphRevision != sceneGraph_.revision() ||
      state.objectRevision != controller.objectDataRevision() || state.materialRevision != scene.materialRevision() ||
      visibilityChanged ||
      (metricBim && (state.bimMetadataRevision != bim->metadataRevision() || state.bimObjectRevision != bim->objectDataRevision()))) {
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
    if (cameraPlacementViewActive()) clearCameraPlacementView();
    if (std::ranges::any_of(state.evaluated, [](const auto& candidate) { return candidate.has_value(); }))
      state.status("Framebuffer resized. Evaluate the cameras on the new pixel grid.");
    state.clearResults();
  }
  const bool readyBim = metricBim && (!outdoor || (ground && (!state.recipe.outdoor->includeSurface ||
      (surface && robotics::isCameraPlacementSurfaceDate(state.recipe.outdoor->surfaceDate)))));
  const bool canEvaluateScene = (directGltf || readyBim) && state.labelsMatch && !state.recipe.targetInstanceIds.empty();
  panel.canEvaluate = canEvaluateScene &&
      panel.activeCandidate && *panel.activeCandidate < state.recipe.candidates.size();
  panel.canOptimize = outdoor && !state.recipe.targetInstanceIds.empty() && !state.evidence.empty() &&
      std::ranges::all_of(state.evidence, [&](const auto& row) { return row.size() == state.recipe.targetInstanceIds.size(); });
  panel.canEvaluateAll = false;
  panel.canExportLayout = weighted && !state.layout.steps.empty();
  panel.estimatedCompute.clear();
  panel.evaluationProgress.clear();
  if (weighted) {
    size_t complete = 0, pending = 0;
    double measuredSeconds = 0;
    for (size_t index = 0; index < state.recipe.candidates.size(); ++index) {
      if (!state.recipe.candidates[index].includedInLayout) continue;
      if (state.layoutEvidence[index].empty()) ++pending;
      else {
        ++complete;
        measuredSeconds += state.evaluationSeconds[index];
      }
    }
    panel.canEvaluateAll = canEvaluateScene && pending != 0 && !state.evaluateAll;
    panel.canOptimize = canEvaluateScene && complete != 0 && pending == 0;
    if (complete + pending > 0) {
      panel.evaluationProgress = std::format("{} of {} eligible options evaluated", complete, complete + pending);
      if (complete == 0)
        panel.estimatedCompute = "The first camera measures the evaluation time.";
      else if (pending)
        panel.estimatedCompute = std::format("Estimated evaluation remaining {:.2f} s",
                                              measuredSeconds * double(pending) / double(complete));
      else
        panel.estimatedCompute = std::format("Camera evaluation took {:.2f} s", measuredSeconds);
    }
  }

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
      setCameraPlacementView(candidate.settings, candidate.frame, metricBim);
    } catch (...) {
      clearCameraPlacementView();
      throw;
    }
    panel.cameraView = true;
  };
  const auto recipeSource = [&] {
    if (!metricBim) throw std::runtime_error("Open the matching IFC model or workspace first");
    const auto path = siteKey.empty() ? directPath : outdoor ? ifcCameraCoverageWorkspacePath() : savedIfcWorkspacePath();
    const auto fingerprint = util::FingerprintFileContent(path);
    if (siteKey.empty()) {
      const auto revisions = bim->modelSourceFingerprints();
      if (revisions.size() != 1 || revisions.front() != fingerprint)
        throw std::runtime_error("The IFC file changed. Reopen its verified revision.");
    }
    return std::pair{path, fingerprint};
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
    if (!canEvaluateScene)
      throw std::runtime_error(outdoor ? "Select an available DTM, set the surface date if used, and choose a target"
                                       : "Select at least one target with available model geometry");
    robotics::CameraPlacementTerrainQuery query;
    if (outdoor) {
      const auto useSurface = state.recipe.outdoor->includeSurface;
      query = terrainQuery(*ground, useSurface ? std::optional(*surface) : std::nullopt);
    }
    refreshSceneObjectData();
    publishBindings();
    const auto candidateIndex = panel.activeCandidate.value();
    const auto authoredCalibration = activeCandidate().settings;
    state.clearLayout();
    state.evaluated.at(candidateIndex).reset();
    state.evidence.at(candidateIndex).clear();
    state.layoutEvidence.at(candidateIndex).clear();
    panel.candidates.at(candidateIndex).results.clear();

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
    const auto scale = metricBim ? bimViewpointMetresPerRendererUnit() : 1.0;
    const auto generation = ++state.generation;
    const auto settings = candidate.settings;
    const auto frame = candidate.frame;
    const auto started = std::chrono::steady_clock::now();
    requestCameraPlacementReadback(settings, frame,
        [this, weak = std::weak_ptr<CameraPlacementState>(cameraPlacement_), generation, candidateIndex,
         identity, revision, objects, materials, bimMetadata, bimObjects, scale, outdoor, metricBim, weighted, bimFilter,
         started, authoredCalibration, query = std::move(query), candidate = std::move(candidate), targetIds,
         slotTargets = std::move(slotTargets)](
            std::span<const SceneDataCapturePixel> pixels, std::string_view error) {
      const auto review = weak.lock();
      if (!review || review->generation != generation) return;
      review->panel.busy = false;
      if (!error.empty()) {
        review->evaluateAll = false;
        review->status(std::string(error), true);
        return;
      }
      if (sceneGraph_.identity() != identity || sceneGraph_.revision() != revision ||
          subs_.sceneController->objectDataRevision() != objects || subs_.sceneManager->materialRevision() != materials ||
          (metricBim && (!subs_.bimManager || subs_.bimManager->metadataRevision() != bimMetadata ||
                       subs_.bimManager->objectDataRevision() != bimObjects))) {
        review->evaluateAll = false;
        review->status("Scene changed during camera evaluation. Evaluate the camera again.", true);
        return;
      }
      if (bimFilter && cameraPlacementBimFilter() != *bimFilter) {
        review->evaluateAll = false;
        review->status("BIM visibility changed during camera evaluation. Evaluate the cameras again.", true);
        return;
      }
      try {
        std::vector<uint64_t> visible(targetIds.size());
        std::vector<float> depth;
        std::vector<uint32_t> instanceIds;
        depth.reserve(pixels.size());
        if (metricBim) instanceIds.resize(pixels.size());
        for (size_t sample = 0; sample < pixels.size(); ++sample) {
          const auto& pixel = pixels[sample];
          depth.push_back(pixel.depth);
          if (metricBim && (pixel.objectId & 0xc0000000u) != 0x80000000u) continue;
          const auto id = pixel.objectId & 0x3fffffffu;
          if (id == 0 || id > slotTargets.size()) continue;
          const auto target = slotTargets[id - 1];
          if (target == kUntrackedTarget) continue;
          ++visible[target];
          if (metricBim) instanceIds[sample] = targetIds[target];
        }
        std::vector<ui::CameraPlacementUiResult> rows;
        std::vector<CameraTargetVisibilityResult> evidenceRows;
        std::vector<robotics::CameraLayoutCameraEvidence> layoutRows;
        const auto toRep103 = robotics::rendererToRosTransform(scale);
        for (size_t index = 0; index < targetIds.size(); ++index) {
          std::vector<PlacementTriangle> triangles;
          const auto geometry = review->targetGeometry.find(targetIds[index]);
          const bool needTriangles = weighted ? !review->layoutSamples.contains(targetIds[index]) :
              (outdoor || visible[index] == 0);
          if (needTriangles && geometry != review->targetGeometry.end() &&
              geometry->second.triangleCount <= robotics::kCameraPlacementMaxTargetTriangles) {
            triangles.reserve(geometry->second.triangleCount);
            for (const auto& draw : geometry->second.draws) {
              for (uint32_t ordinal = 0; ordinal < draw.triangleCount; ++ordinal) {
                const auto face = metricBim ? subs_.bimManager->measurementSourceFace(draw.node, ordinal)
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
          if (weighted) {
            if (needTriangles)
              review->layoutSamples.emplace(targetIds[index], robotics::sampleCameraLayoutSurface(triangles));
            const auto& samples = review->layoutSamples.at(targetIds[index]);
            const auto& requirement = review->recipe.bimLayout->targets.at(index);
            auto evidence = robotics::evaluateCameraLayoutSurface(candidate, authoredCalibration, samples, depth,
                instanceIds, targetIds[index], requirement.minimumPixelsPerMetre, query);
            const auto covered = std::ranges::count(evidence.samples, robotics::CameraLayoutSampleState::Covered);
            const auto unresolved = std::ranges::count_if(evidence.samples, [](const auto sample) {
              return sample == robotics::CameraLayoutSampleState::Unknown ||
                     sample == robotics::CameraLayoutSampleState::Disagrees;
            });
            rows.push_back({.instanceId = targetIds[index], .visiblePixels = visible[index],
                .status = covered > 0 ? "Confirmed" : samples.empty() || unresolved > 0 ? "Unresolved" : "Uncovered",
                .detail = samples.empty() ? "No qualified target surface geometry" :
                    std::format("{} of {} surface samples confirmed · {} unresolved · {} visibility disagreements",
                                  covered, samples.size(), unresolved, evidence.disagreements)});
            layoutRows.push_back(std::move(evidence));
            continue;
          }
          if (needTriangles && geometry != review->targetGeometry.end() &&
              geometry->second.triangleCount > robotics::kCameraPlacementMaxTargetTriangles) {
            evidenceRows.push_back({.analysisLimited = true});
            rows.push_back(placementResult(targetIds[index], evidenceRows.back()));
            continue;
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
        review->layoutEvidence.at(candidateIndex) = std::move(layoutRows);
        review->evaluationSeconds.at(candidateIndex) =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();
        review->status(std::format("{} evaluated at {} × {}", candidate.name,
                                  candidate.settings.width, candidate.settings.height));
      } catch (const std::exception& issue) {
        review->evaluateAll = false;
        review->status(issue.what(), true);
      }
    }, bimFilter ? &*bimFilter : nullptr);
    panel.busy = true;
    panel.cameraView = true;
    state.status("Evaluating camera visibility…");
  };

  if (state.evaluateAll && !panel.busy) {
    const auto next = std::ranges::find_if(state.recipe.candidates, [&](const auto& candidate) {
      const size_t index = &candidate - state.recipe.candidates.data();
      return candidate.includedInLayout && state.layoutEvidence[index].empty();
    });
    if (next == state.recipe.candidates.end()) {
      state.evaluateAll = false;
      state.status("All eligible camera options evaluated. Choose Optimize layout.");
    } else {
      panel.activeCandidate = static_cast<size_t>(next - state.recipe.candidates.begin());
      try {
        evaluate();
      } catch (const std::exception& error) {
        state.evaluateAll = false;
        state.status(error.what(), true);
      }
    }
  }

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
          if (recipe.outdoor || recipe.bimLayout) {
            const auto [path, fingerprint] = recipeSource();
            if (recipe.bimLayout) {
              if (fingerprint != recipe.bimLayout->sourceFingerprint)
                throw std::runtime_error("The IFC model or workspace differs from the saved camera recipe");
              recipe.bimLayout->sourcePath = path;
            }
            if (recipe.outdoor) {
              if (!outdoor || fingerprint != recipe.outdoor->workspaceFingerprint)
                throw std::runtime_error("The IFC workspace differs from the saved terrain camera recipe");
              const auto checkLayer = [&](const auto& reference, util::SiteTerrainRole role) {
                const auto* layer = terrainLayer(layers, reference.key, role);
                if (!layer || layer->layer.fingerprint != reference.fingerprint)
                  throw std::runtime_error("A terrain layer is unavailable or differs from the saved camera recipe");
              };
              checkLayer(recipe.outdoor->ground, util::SiteTerrainRole::Ground);
              if (recipe.outdoor->surface) checkLayer(*recipe.outdoor->surface, util::SiteTerrainRole::Surface);
              recipe.outdoor->workspacePath = path;
            }
            for (const auto id : recipe.targetInstanceIds) {
              if (id == 0 || id > state.bimTargetKeys.size())
                throw std::runtime_error("An IFC target is unavailable in the active workspace");
            }
            clearCameraPlacementView();
          } else {
            updateLabels(recipe.labelPath, recipe.labelSha256, recipe.targetInstanceIds);
          }
          state.recipe = std::move(recipe);
          state.syncCandidates();
          if (metricBim) publishBindings();
          panel.activeCandidate = state.recipe.candidates.empty() ? std::nullopt : std::optional<size_t>{0};
          state.status("Camera recipe loaded");
          break;
        }
        case Kind::SaveRecipe: {
          if (metricBim) {
            const auto [path, fingerprint] = recipeSource();
            if (outdoor) {
              if (!ground || (state.recipe.outdoor->surface && !surface))
                throw std::runtime_error("Choose available terrain layers before saving the camera recipe");
              state.recipe.outdoor->workspacePath = path;
              state.recipe.outdoor->workspaceFingerprint = fingerprint;
            }
            if (weighted) {
              state.recipe.bimLayout->sourcePath = path;
              state.recipe.bimLayout->sourceFingerprint = fingerprint;
            }
          }
          robotics::writeCameraPlacementRecipe(util::pathFromUtf8(action->path), state.recipe);
          state.status("Camera recipe saved");
          break;
        }
        case Kind::ExportSensorSpec: {
          const auto& evaluated = state.evaluated.at(panel.activeCandidate.value());
          robotics::writeCameraPlacementSensorSpec(util::pathFromUtf8(action->path),
              weighted ? activeCandidate() : evaluated ? *evaluated : effectiveCandidate());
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
            candidate = viewportCameraPlacement(extent, metricBim ? bimViewpointMetresPerRendererUnit() : 1.0);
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
          state.layoutEvidence.emplace_back();
          state.evaluationSeconds.push_back(0);
          state.clearLayout();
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
          state.layoutEvidence.erase(state.layoutEvidence.begin() + action->candidateIndex);
          state.evaluationSeconds.erase(state.evaluationSeconds.begin() + action->candidateIndex);
          state.clearLayout();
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
          auto* rules = weighted ? &state.recipe.bimLayout->targets : nullptr;
          const auto rulePosition = position - targets.begin();
          if (position != targets.end() && *position == action->instanceId) {
            targets.erase(position);
            if (rules) rules->erase(rules->begin() + rulePosition);
          } else {
            if (targets.size() >= robotics::kCameraPlacementMaxTargets)
              throw std::runtime_error("The camera recipe has reached its target limit");
            targets.insert(position, action->instanceId);
            if (rules) rules->insert(rules->begin() + rulePosition, {.instanceId = action->instanceId});
          }
          state.updateTargetChecks();
          state.clearResults();
          publishBindings();
          break;
        }
        case Kind::Evaluate: evaluate(); break;
        case Kind::EvaluateAll:
          if (!panel.canEvaluateAll) throw std::runtime_error("Choose targets and eligible cameras to evaluate");
          state.evaluateAll = true;
          break;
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
        case Kind::SetWeightedLayout:
          if (!outdoor) throw std::runtime_error("Indoor IFC comparisons use weighted surface coverage");
          if (action->enabled && !weighted) {
            auto& setup = state.recipe.bimLayout.emplace();
            setup.cameraBudget = state.recipe.outdoor->cameraBudget;
            for (const auto id : state.recipe.targetInstanceIds) setup.targets.push_back({.instanceId = id});
          } else if (!action->enabled && weighted) {
            for (auto& candidate : state.recipe.candidates) candidate.includedInLayout = true;
            state.recipe.bimLayout.reset();
          }
          state.syncCandidates();
          publishBindings();
          break;
        case Kind::EditTargetRequirement: {
          if (!weighted) throw std::runtime_error("Enable weighted layout to set coverage requirements");
          const CameraPlacementTargetRequirement requirement{action->instanceId, action->weight, action->minimumPixelsPerMetre,
                                                             action->requiredViews, action->requiredFraction};
          auto& requirements = state.recipe.bimLayout->targets;
          const auto target = std::ranges::find(requirements, requirement.instanceId, &CameraPlacementTargetRequirement::instanceId);
          if (target == requirements.end() || !robotics::isCameraPlacementTargetRequirementValid(requirement))
            throw std::runtime_error("Enter valid coverage requirements for a selected target");
          const bool densityChanged = target->minimumPixelsPerMetre != requirement.minimumPixelsPerMetre;
          *target = requirement;
          state.updateTargetChecks();
          if (densityChanged) state.clearResults();
          else state.clearLayout();
          state.status("Target requirements updated");
          break;
        }
        case Kind::SetCandidateIncluded:
          if (!weighted) throw std::runtime_error("Enable weighted layout to exclude a camera option");
          state.recipe.candidates.at(action->candidateIndex).includedInLayout = action->enabled;
          panel.candidates.at(action->candidateIndex).includedInLayout = action->enabled;
          state.clearLayout();
          break;
        case Kind::SetCameraBudget:
          if (!metricBim || action->cameraBudget == 0 || action->cameraBudget > robotics::kCameraPlacementMaxCandidates)
            throw std::runtime_error("Enter a valid camera budget");
          if (outdoor) state.recipe.outdoor->cameraBudget = static_cast<uint32_t>(action->cameraBudget);
          if (weighted) state.recipe.bimLayout->cameraBudget = static_cast<uint32_t>(action->cameraBudget);
          state.clearLayout();
          break;
        case Kind::Optimize: {
          if (!panel.canOptimize) throw std::runtime_error("Evaluate each eligible camera option first");
          if (weighted) {
            const auto started = std::chrono::steady_clock::now();
            std::vector<robotics::CameraLayoutTarget> targets;
            for (const auto& rule : state.recipe.bimLayout->targets)
              targets.push_back({rule, state.layoutSamples.at(rule.instanceId).size()});
            std::vector<robotics::CameraLayoutCameraEvidence> evidence;
            for (const auto& row : state.layoutEvidence) {
              if (row.empty()) evidence.resize(evidence.size() + targets.size());
              else evidence.insert(evidence.end(), row.begin(), row.end());
            }
            const auto budget = std::min<size_t>(state.recipe.bimLayout->cameraBudget, state.recipe.candidates.size());
            state.clearLayout();
            state.layout = robotics::selectCameraLayout(targets, evidence, state.recipe.candidates, budget);
            for (const auto& step : state.layout.steps)
              panel.layoutRows.push_back(std::format("{} · +{:.3f} weighted coverage",
                  state.recipe.candidates[step.candidateIndex].name, step.gain));
            size_t met = 0;
            for (size_t index = 0; index < state.layout.targets.size(); ++index) {
              const auto& row = state.layout.targets[index];
              const auto& rule = targets[index].requirement;
              const auto target = std::ranges::find(panel.targets, row.instanceId, &ui::CameraPlacementUiTarget::instanceId);
              const bool meets = row.sampleCount != 0 &&
                  double(row.metSamples) / double(row.sampleCount) >= rule.requiredFraction;
              met += meets;
              panel.layoutRows.push_back(std::format("{} · {} · {}/{} samples meet {}-view requirement ({:.0f}% needed) · "
                  "{} blind · {} unresolved", meets ? "Met" : "Unmet", target->name, row.metSamples, row.sampleCount,
                  rule.requiredViews, rule.requiredFraction * 100.0, row.blindSamples, row.unknownSamples));
            }
            const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started);
            state.status(std::format("{} mounts meet {} of {} target requirements · score {:.3f} · selection {:.1f} ms",
                state.layout.steps.size(), met, targets.size(), state.layout.score, elapsed.count()));
            break;
          }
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
        case Kind::ExportLayout: {
          if (state.layout.steps.empty()) throw std::runtime_error("Optimize a layout before exporting its cameras");
          if (action->path.empty()) throw std::runtime_error("Choose a folder for the camera specifications");
          const auto destination = std::filesystem::absolute(util::pathFromUtf8(action->path));
          if (std::filesystem::exists(destination) && !std::filesystem::is_empty(destination))
            throw std::runtime_error("Choose a new or empty folder for the camera specifications");
          std::filesystem::create_directories(destination);
          std::vector<std::filesystem::path> written;
          try {
            for (size_t index = 0; index < state.layout.steps.size(); ++index) {
              const auto& step = state.layout.steps[index];
              const auto path = destination / std::format("camera-{:03}.json", index + 1);
              robotics::writeCameraPlacementSensorSpec(path, state.recipe.candidates[step.candidateIndex]);
              written.push_back(path);
            }
          } catch (...) {
            for (const auto& path : written) {
              std::error_code cleanupError;
              std::filesystem::remove(path, cleanupError);
            }
            throw;
          }
          state.status(std::format("Exported {} calibrated camera specifications", written.size()));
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
          panel.candidates.at(action->candidateIndex) = {.name = candidate.name, .calibration = candidate.settings,
                                                         .includedInLayout = candidate.includedInLayout};
          state.evaluated.at(action->candidateIndex).reset();
          state.evidence.at(action->candidateIndex).clear();
          state.layoutEvidence.at(action->candidateIndex).clear();
          state.evaluationSeconds.at(action->candidateIndex) = 0;
          state.clearLayout();
          if (panel.cameraView) setView();
          state.status("Camera calibration updated");
          break;
        }
      }
    } catch (const std::exception& error) {
      state.status(error.what(), true);
    }
  }

  if (cameraPlacementViewActive() || (!directGltf && !metricBim) || !subs_.guiManager->cameraPlacementVisible() ||
      viewportBounds.size.x <= 0 || viewportBounds.size.y <= 0)
    return;
  auto* viewport = ImGui::GetMainViewport();
  if (!viewport || viewport->Size.x <= 0 || viewport->Size.y <= 0) return;
  const glm::dvec2 pixels(viewport->Size.x, viewport->Size.y);
  refreshCameraData();
  const glm::dmat4 viewProjection(buffers_.cameraData.unjitteredViewProj);
  const auto fromRep103 = glm::inverse(robotics::rendererToRosTransform(metricBim ? bimViewpointMetresPerRendererUnit() : 1.0));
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
  if (!state.layout.targets.empty()) {
    size_t markers = 0;
    constexpr size_t maxMarkers = 256;
    for (size_t target = 0; target < state.layout.targets.size() && markers < maxMarkers; ++target) {
      const auto& result = state.layout.targets[target];
      const auto& rule = state.recipe.bimLayout->targets[target];
      const auto& samples = state.layoutSamples.at(result.instanceId);
      for (size_t sample = 0; sample < samples.size() && markers < maxMarkers; ++sample) {
        if (result.verifiedViews[sample] >= rule.requiredViews) continue;
        const auto position = glm::dvec3(fromRep103 * glm::dvec4(samples[sample].position, 1));
        if (const auto point = ProjectMeasurementPoint(viewProjection, pixels, position)) {
          draw->AddCircleFilled(screen(point->screenPixels), 2.5f, selectionColor);
          ++markers;
        }
      }
    }
  }
  for (size_t index = 0; index < state.recipe.candidates.size(); ++index) {
    const auto& candidate = state.recipe.candidates[index];
    const auto& lens = candidate.settings;
    const auto active = panel.activeCandidate == index;
    const bool chosen = std::ranges::find(state.layout.steps, index, &robotics::CameraLayoutStep::candidateIndex)
        != state.layout.steps.end();
    const auto color = chosen ? IM_COL32(107, 218, 172, 250) :
        active ? IM_COL32(108, 199, 255, 255) : IM_COL32(149, 170, 196, 197);
    const auto thickness = active || chosen ? 2.0f : 1.2f;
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
