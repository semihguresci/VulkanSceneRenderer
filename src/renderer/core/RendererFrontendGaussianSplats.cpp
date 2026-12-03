#include "Container/renderer/core/RendererFrontend.h"

#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/effects/GaussianSplatPass.h"
#include "Container/renderer/lighting/LightingManager.h"
#include "Container/renderer/pipeline/RuntimeShaderCompiler.h"
#include "Container/renderer/platform/VulkanContextInitializer.h"
#include "Container/renderer/resources/FrameResourceManager.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/renderer/scene/SceneProviderSynchronizer.h"
#include "Container/renderer/temporal/TemporalManager.h"
#include "Container/scene/GaussianSplatAsset.h"
#include "Container/utility/Platform.h"
#include "Container/utility/SceneManager.h"

#include <algorithm>
#include <nlohmann/json.hpp>

namespace container::renderer {
namespace {

std::vector<GaussianSplatInstance> collectGaussianSplatInstances(
    const container::scene::SceneManager& manager, const container::scene::SceneGraph& graph,
    const SceneController* controller) {
  std::vector<GaussianSplatInstance> instances;
  const auto& asset = manager.gaussianSplatAsset();
  if (!asset)
    return instances;
  for (uint32_t id = 0; id < graph.nodeCount(); ++id) {
    const auto& node = *graph.getNode(id);
    if (node.sourceNodeIndex < 0 || !graph.isNodeEffectivelyVisible(id))
      continue;
    for (const auto& field : manager.gaussianSplatFieldsForNode(node.sourceNodeIndex)) {
      instances.push_back({
          .fieldIndex = static_cast<uint32_t>(&field - asset->fields.data()),
          .world = controller ? controller->presentationWorldTransform(id) : node.worldTransform,
          .nodeIndex = id});
    }
  }
  return instances;
}

} // namespace

void RendererFrontend::ensureGaussianSplatPass() {
  if (subs_.gaussianSplatPass)
    return;
  auto next = std::make_unique<GaussianSplatPass>(
      svc_.ctx.deviceWrapper, svc_.allocationManager, svc_.pipelineManager);
  next->createPipelines(
      activeShaderReload_ ? activeShaderReload_->directory : container::util::executableDirectory(),
      subs_.frameResourceManager->lightingLayout(),
      subs_.frameResourceManager->oitLayout(),
      subs_.lightingManager->lightDescriptorSetLayout(),
      resources_.renderPasses.lighting, resources_.renderPasses.forwardLighting,
      resources_.renderPasses.deferredLightingMsaa);
  subs_.gaussianSplatPass = std::move(next);
}

void RendererFrontend::createGaussianSplatPipelines(
    const std::filesystem::path& shaderDirectory) {
  if (!subs_.gaussianSplatPass)
    return;
  subs_.gaussianSplatPass->createPipelines(
      shaderDirectory, subs_.frameResourceManager->lightingLayout(),
      subs_.frameResourceManager->oitLayout(),
      subs_.lightingManager->lightDescriptorSetLayout(),
      resources_.renderPasses.lighting, resources_.renderPasses.forwardLighting,
      resources_.renderPasses.deferredLightingMsaa);
}

void RendererFrontend::applyGaussianSplatFootprintFilter(GaussianSplatFootprintFilter filter) {
  if (filter == gaussianSplatFilter_)
    return;
  gaussianSplatFilter_ = filter;
  // Temporal resolve reads the composited OIT samples, including splats.
  if (subs_.temporalManager && !referencePathActive() &&
      ((subs_.sceneManager && subs_.sceneManager->gaussianSplatAsset()) || !siteGaussianSplatDraws().empty()))
    subs_.temporalManager->reset("Gaussian splat footprint filter changed");
}

void RendererFrontend::prepareGaussianSplatFrame(FrameRecordParams& frame) {
  auto* resources = subs_.frameResourceManager ? subs_.frameResourceManager->frame(frame.runtime.imageIndex) : nullptr;
  if (resources) resources->gaussianOitDraws = false;
  if (!subs_.sceneManager)
    return;
  updateSiteGaussianTileFrame(frame);
  const auto& asset = subs_.sceneManager->gaussianSplatAsset();
  const auto siteLayers = siteGaussianSplatDraws();
  if (asset || !siteLayers.empty())
    ensureGaussianSplatPass();
  if (!subs_.gaussianSplatPass)
    return;
  subs_.gaussianSplatPass->setAsset(asset);
  if (frame.runtime.activeTechnique != RenderTechniqueId::ForwardRaster &&
      frame.runtime.activeTechnique != RenderTechniqueId::DeferredRaster) {
    // This image's fence has retired even though the new technique won't draw
    // splats. Release any generation retained by its last raster submission.
    (void)subs_.gaussianSplatPass->captureFrame(frame.runtime.imageIndex, {});
    return;
  }
  const auto instances = collectGaussianSplatInstances(*subs_.sceneManager, sceneGraph_, subs_.sceneController.get());
  const auto imageIndex = frame.runtime.imageIndex;
  const auto clipBuffers = subs_.sceneManager->sceneClipBuffers();
  const auto clip = imageIndex < clipBuffers.size() ? clipBuffers[imageIndex].buffer : VK_NULL_HANDLE;
  frame.gaussianSplats = subs_.gaussianSplatPass->captureFrame(imageIndex, instances, siteLayers, clip);
  frame.gaussianSplats.footprintFilter = gaussianSplatFilter_;
  frame.services.gaussianSplatPass = subs_.gaussianSplatPass.get();
  if (resources) resources->gaussianOitDraws = frame.gaussianSplats.hasDraws();
}

GaussianSplatSceneProviderSyncInput RendererFrontend::gaussianSplatProviderInput() const {
  if (!subs_.sceneManager)
    return {};
  return gaussianSplatProviderInput(*subs_.sceneManager, sceneGraph_, subs_.sceneController.get());
}

GaussianSplatSceneProviderSyncInput RendererFrontend::gaussianSplatProviderInput(
    const container::scene::SceneManager& manager, const container::scene::SceneGraph& graph,
    const SceneController* controller) const {
  if (!manager.gaussianSplatAsset())
    return {};
  const auto& asset = *manager.gaussianSplatAsset();
  GaussianSplatSceneProviderSyncInput input{
      .available = true,
      .sphericalHarmonicCoefficientCount = asset.sphericalHarmonicCoefficientCount(),
      .geometryRevision = manager.geometryRevision(),
      .displayName = container::util::pathToUtf8(
          container::util::pathFromUtf8(activePrimaryModelPath_).filename())};
  for (uint32_t id = 0; id < graph.nodeCount(); ++id) {
    const auto& node = *graph.getNode(id);
    if (node.sourceNodeIndex < 0 || !graph.isNodeEffectivelyVisible(id))
      continue;
    for (const auto& field : manager.gaussianSplatFieldsForNode(node.sourceNodeIndex))
      input.splatCount += field.splats.size();
    const auto world = controller ? controller->presentationWorldTransform(id) : node.worldTransform;
    const auto bounds = manager.gaussianSplatNodeBounds(node.sourceNodeIndex, world);
    if (!bounds.valid)
      continue;
    input.bounds.min = input.bounds.valid ? glm::min(input.bounds.min, bounds.min) : bounds.min;
    input.bounds.max = input.bounds.valid ? glm::max(input.bounds.max, bounds.max) : bounds.max;
    input.bounds.valid = true;
  }
  return input;
}

void RendererFrontend::appendGaussianSplatTelemetry(nlohmann::json& json) const {
  appendNeuralCaptureTelemetry(json);
  if (!subs_.sceneManager || !subs_.sceneManager->gaussianSplatAsset())
    return;
  const auto& manager = *subs_.sceneManager;
  const auto& asset = *manager.gaussianSplatAsset();
  const auto instances = collectGaussianSplatInstances(manager, sceneGraph_, subs_.sceneController.get());
  size_t visibleSplats = 0;
  for (const auto& instance : instances)
    visibleSplats += asset.fields[instance.fieldIndex].splats.size();
  json["gaussianSplats"] = {
      {"footprintFilter", gaussianSplatFootprintFilterName(gaussianSplatFilter_)},
      {"splatCount", asset.splatCount()},
      {"fieldCount", asset.fields.size()},
      {"visibleInstances", instances.size()},
      {"visibleSplats", visibleSplats},
      {"sphericalHarmonicCoefficientCount", asset.sphericalHarmonicCoefficientCount()},
      {"residentBytes", subs_.gaussianSplatPass ? subs_.gaussianSplatPass->allocationBytes() : 0}};
}

} // namespace container::renderer
