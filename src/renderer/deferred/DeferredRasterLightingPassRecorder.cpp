#include "Container/renderer/deferred/DeferredRasterLightingPassRecorder.h"

#include "Container/renderer/bim/BimLightingOverlayRecorder.h"
#include "Container/renderer/bim/BimSurfaceRasterPassRecorder.h"
#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/core/RenderPassScopeRecorder.h"
#include "Container/renderer/deferred/DeferredDirectionalLightingRecorder.h"
#include "Container/renderer/deferred/DeferredLightingDescriptorPlanner.h"
#include "Container/renderer/deferred/DeferredLightingPassPlanner.h"
#include "Container/renderer/deferred/DeferredPointLightingDrawPlanner.h"
#include "Container/renderer/deferred/DeferredPointLightingRecorder.h"
#include "Container/renderer/deferred/DeferredRasterDebugOverlayPlanner.h"
#include "Container/renderer/deferred/DeferredRasterDebugOverlayRecorder.h"
#include "Container/renderer/deferred/DeferredRasterFrameState.h"
#include "Container/renderer/deferred/DeferredRasterLighting.h"
#include "Container/renderer/deferred/DeferredRasterPipelineBridge.h"
#include "Container/renderer/deferred/DeferredRasterResourceBridge.h"
#include "Container/renderer/deferred/DeferredTransparentOitRecorder.h"
#include "Container/renderer/effects/OitManager.h"
#include "Container/renderer/effects/ScreenReflectionSettings.h"
#include "Container/renderer/lighting/LightingManager.h"
#include "Container/renderer/lighting/DdgiManager.h"
#include "Container/renderer/scene/SceneController.h"
#include "Container/renderer/scene/SceneTransparentDrawPlanner.h"
#include "Container/renderer/scene/SceneViewport.h"
#include "Container/utility/GuiManager.h"

#include <array>
#include <span>
#include <utility>
#include <vector>

namespace container::renderer {

namespace {

void finishDeferredResolvedDepth(VkCommandBuffer cmd, const FrameRecordParams& p) {
  // The MS lighting scope samples the resolved depth for contact shadows but
  // does not attach it. Give post-processing the same final depth layout as
  // the ordinary Deferred lighting scope.
  const VkImage depth = deferredRasterImage(p, DeferredRasterImageId::DepthStencil);
  if (depth == VK_NULL_HANDLE)
    return;
  constexpr auto sampledStages = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                 VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
  const VkImageMemoryBarrier2 barrier{
      .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
      .srcStageMask = sampledStages,
      .srcAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
      .dstStageMask = sampledStages,
      .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL,
      .newLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = depth,
      .subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT, 0, 1, 0, 1}};
  const VkDependencyInfo dependency{
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .imageMemoryBarrierCount = 1,
      .pImageMemoryBarriers = &barrier};
  vkCmdPipelineBarrier2(cmd, &dependency);
}

bool hasRenderableDrawCommands(const FrameDrawLists &draws) {
  return hasOpaqueDrawCommands(draws) || hasTransparentDrawCommands(draws);
}

DeferredLightingDisplayMode
deferredLightingDisplayMode(container::ui::GBufferViewMode mode) {
  if (static_cast<uint32_t>(mode) >= 100u)
    return DeferredLightingDisplayMode::Lit;
  switch (mode) {
  case container::ui::GBufferViewMode::Lit:
  case container::ui::GBufferViewMode::Overview:
    return DeferredLightingDisplayMode::Lit;
  case container::ui::GBufferViewMode::Transparency:
  case container::ui::GBufferViewMode::CaptureCoverage:
  case container::ui::GBufferViewMode::CaptureOverlap:
  case container::ui::GBufferViewMode::CaptureOcclusion:
    return DeferredLightingDisplayMode::Transparency;
  case container::ui::GBufferViewMode::Revealage:
    return DeferredLightingDisplayMode::Revealage;
  case container::ui::GBufferViewMode::SurfaceNormals:
    return DeferredLightingDisplayMode::SurfaceNormals;
  case container::ui::GBufferViewMode::ObjectSpaceNormals:
    return DeferredLightingDisplayMode::ObjectSpaceNormals;
  default:
    return DeferredLightingDisplayMode::Other;
  }
}

VkDescriptorSet deferredRasterSceneDescriptorSet(const FrameRecordParams &p) {
  return deferredRasterDescriptorSet(p, DeferredRasterDescriptorSetId::Scene);
}

VkDescriptorSet
deferredRasterBimSceneDescriptorSet(const FrameRecordParams &p) {
  return deferredRasterDescriptorSet(p,
                                     DeferredRasterDescriptorSetId::BimScene);
}

VkDescriptorSet
deferredRasterTiledLightingDescriptorSet(const FrameRecordParams &p) {
  return deferredRasterDescriptorSet(
      p, DeferredRasterDescriptorSetId::TiledLighting);
}

DeferredLightingFrameInputs deferredLightingFrameInputs(
    const FrameRecordParams &p, const DeferredRasterLightingPassServices &services) {
  const auto *guiManager = services.guiManager;
  const auto *lightingManager = services.lightingManager;
  const auto fallbackDisplayMode = services.fallbackDisplayMode.value_or(
      container::ui::GBufferViewMode::Overview);
  DeferredLightingFrameInputs inputs{};
  inputs.displayMode = deferredLightingDisplayMode(
      currentDisplayMode(guiManager, fallbackDisplayMode));
  inputs.guiAvailable = guiManager != nullptr;
  inputs.wireframeSupported = p.debug.wireframe.enabled;
  inputs.wireframeSettings = p.debug.wireframe;
  inputs.wireframeWideLinesSupported = p.debug.wireframeWideLinesSupported;
  if (guiManager != nullptr) {
    inputs.normalValidationSettings = guiManager->normalValidationSettings();
    inputs.geometryOverlayRequested = guiManager->showGeometryOverlay();
    if (!guiManager->editorOverlaysEnabled()) {
      inputs.normalValidationSettings.enabled = false;
      inputs.geometryOverlayRequested = false;
    }
  }
  // The frontend enables technical elevation for the editor or a scripted capture.
  inputs.wireframeSupported |= p.bim.technicalElevation.enabled;
  inputs.bimTechnicalElevation = {
      .enabled = p.bim.technicalElevation.enabled && !p.screenshot.sceneLinear,
      .hiddenLineOverlay = p.bim.technicalElevation.hiddenLineOverlay,
      .depthTestLines = p.bim.technicalElevation.depthTestLines,
      .lineColor = p.bim.technicalElevation.lineColor,
      .lineWidth = p.bim.technicalElevation.lineWidth,
      .overlayIntensity = p.bim.technicalElevation.overlayIntensity};
  inputs.debugDirectionalOnly = p.debug.debugDirectionalOnly;
  inputs.debugVisualizePointLightStencil =
      p.debug.debugVisualizePointLightStencil;
  if (guiManager != nullptr && !guiManager->editorOverlaysEnabled()) {
    inputs.debugVisualizePointLightStencil = false;
  }
  if (p.screenshot.sceneLinear) {
    inputs.wireframeSupported = false;
    inputs.wireframeSettings.enabled = false;
    inputs.normalValidationSettings.enabled = false;
    inputs.geometryOverlayRequested = false;
    inputs.debugVisualizePointLightStencil = false;
  }
  inputs.tileCullPassActive = services.tileCullPassActive;
  inputs.tiledLightingReady = lightingManager && lightingManager->isTiledLightingReady();
  inputs.clusteredCapacityLimited = lightingManager && lightingManager->tiledCapacityLimited();
  inputs.depthSamplingReady =
      deferredRasterImageViewReady(p, DeferredRasterImageId::DepthSamplingView);
  inputs.tiledDescriptorSetReady =
      deferredRasterTiledLightingDescriptorSet(p) != VK_NULL_HANDLE;
  inputs.transparentDrawCommandsAvailable = hasTransparentDrawCommands(p) || hasBimNativeOitDrawCommands(p);
  inputs.pointLightCount = lightingManager
      ? static_cast<uint32_t>(lightingManager->pointLightsSsbo().size()) : 0u;
  inputs.pipelines = {.directionalLight = deferredRasterPipelineReady(
                          p, DeferredRasterPipelineId::DirectionalLight),
                      .wireframeDepth = deferredRasterPipelineReady(
                          p, DeferredRasterPipelineId::WireframeDepth),
                      .wireframeNoDepth = deferredRasterPipelineReady(
                          p, DeferredRasterPipelineId::WireframeNoDepth),
                      .objectNormalDebug = deferredRasterPipelineReady(
                          p, DeferredRasterPipelineId::ObjectNormalDebug),
                      .normalValidation = deferredRasterPipelineReady(
                          p, DeferredRasterPipelineId::NormalValidation),
                      .surfaceNormalLine = deferredRasterPipelineReady(
                          p, DeferredRasterPipelineId::SurfaceNormalLine),
                      .geometryDebug = deferredRasterPipelineReady(
                          p, DeferredRasterPipelineId::GeometryDebug),
                      .tiledPointLight = deferredRasterPipelineReady(
                          p, DeferredRasterPipelineId::TiledPointLight),
                      .pointLight = deferredRasterPipelineReady(
                          p, DeferredRasterPipelineId::PointLight),
                      .pointLightStencilDebug = deferredRasterPipelineReady(
                          p, DeferredRasterPipelineId::PointLightStencilDebug),
                      .stencilVolume = deferredRasterPipelineReady(
                          p, DeferredRasterPipelineId::StencilVolume)};
  return inputs;
}

bool hasBimRenderableGeometry(const FrameRecordParams &p) {
  const auto &bimScene = p.bim.scene;
  bool hasRenderable = false;
  for (const FrameDrawLists *draws : bimSurfaceDrawListSet(p.bim)) {
    hasRenderable = hasRenderable || hasRenderableDrawCommands(*draws);
  }
  return deferredRasterBimSceneDescriptorSet(p) != VK_NULL_HANDLE &&
         bimScene.vertexSlice.buffer != VK_NULL_HANDLE &&
         bimScene.indexSlice.buffer != VK_NULL_HANDLE && hasRenderable;
}

BimSurfaceDrawLists surfaceDrawLists(const FrameDrawLists &draws) {
  return {
      .opaqueDrawCommands = draws.opaqueDrawCommands,
      .opaqueSingleSidedDrawCommands = draws.opaqueSingleSidedDrawCommands,
      .opaqueWindingFlippedDrawCommands =
          draws.opaqueWindingFlippedDrawCommands,
      .opaqueDoubleSidedDrawCommands = draws.opaqueDoubleSidedDrawCommands,
      .transparentDrawCommands = draws.transparentDrawCommands,
      .transparentSingleSidedDrawCommands =
          draws.transparentSingleSidedDrawCommands,
      .transparentWindingFlippedDrawCommands =
          draws.transparentWindingFlippedDrawCommands,
      .transparentDoubleSidedDrawCommands =
          draws.transparentDoubleSidedDrawCommands,
  };
}

BimSurfaceFramePassDrawSources
bimSurfaceFramePassDrawSources(const FrameBimResources &bim) {
  return {.mesh = surfaceDrawLists(bim.draws),
          .pointPlaceholders = surfaceDrawLists(bim.pointDraws),
          .curvePlaceholders = surfaceDrawLists(bim.curveDraws),
          .opaqueMeshDrawsUseGpuVisibility =
              bim.opaqueMeshDrawsUseGpuVisibility,
          .transparentMeshDrawsUseGpuVisibility =
              bim.transparentMeshDrawsUseGpuVisibility};
}

SceneTransparentDrawLists
sceneTransparentDrawLists(const FrameDrawLists &draws) {
  return {
      .aggregate = draws.transparentDrawCommands,
      .singleSided = draws.transparentSingleSidedDrawCommands,
      .windingFlipped = draws.transparentWindingFlippedDrawCommands,
      .doubleSided = draws.transparentDoubleSidedDrawCommands,
  };
}

DeferredDebugOverlayFrameState
deferredDebugOverlayFrameState(const DeferredLightingFrameState &state) {
  return {.wireframeFullMode = state.wireframeFullMode,
          .wireframeOverlayMode = state.wireframeOverlayMode,
          .objectSpaceNormalsEnabled = state.objectSpaceNormalsEnabled,
          .geometryOverlayEnabled = state.geometryOverlayEnabled,
          .normalValidationEnabled = state.normalValidationEnabled,
          .surfaceNormalLinesEnabled = state.surfaceNormalLinesEnabled,
          .wireframeDepthTest = state.wireframeSettings.depthTest,
          .wireframeLineWidth = state.wireframeSettings.lineWidth,
          .surfaceNormalLineWidth = state.surfaceNormalLineWidth};
}

bool frameDebugGeometryReady(VkDescriptorSet descriptorSet,
                             const FrameSceneGeometry &scene) {
  return descriptorSet != VK_NULL_HANDLE &&
         scene.vertexSlice.buffer != VK_NULL_HANDLE &&
         scene.indexSlice.buffer != VK_NULL_HANDLE;
}

DeferredDebugOverlayInputs
deferredDebugOverlayInputs(const FrameRecordParams &p,
                           const DeferredLightingFrameState &lightingState) {
  DeferredDebugOverlayInputs inputs{};
  inputs.frameState = deferredDebugOverlayFrameState(lightingState);
  inputs.pipelines = {
      .wireframeDepth = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::WireframeDepth),
      .wireframeNoDepth = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::WireframeNoDepth),
      .wireframeDepthFrontCull = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::WireframeDepthFrontCull),
      .wireframeNoDepthFrontCull = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::WireframeNoDepthFrontCull),
      .objectNormalDebug = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::ObjectNormalDebug),
      .objectNormalDebugFrontCull = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::ObjectNormalDebugFrontCull),
      .objectNormalDebugNoCull = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::ObjectNormalDebugNoCull),
      .geometryDebug = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::GeometryDebug),
      .normalValidation = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::NormalValidation),
      .normalValidationFrontCull = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::NormalValidationFrontCull),
      .normalValidationNoCull = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::NormalValidationNoCull),
      .surfaceNormalLine = deferredRasterPipelineReady(
          p, DeferredRasterPipelineId::SurfaceNormalLine),
  };
  inputs.bindlessPushConstantsReady = p.pushConstants.bindless != nullptr;
  inputs.wireframePushConstantsReady = p.pushConstants.wireframe != nullptr;
  inputs.normalValidationPushConstantsReady =
      p.pushConstants.normalValidation != nullptr;
  inputs.surfaceNormalPushConstantsReady =
      p.pushConstants.surfaceNormal != nullptr;

  const bool sceneGeometryReady =
      frameDebugGeometryReady(deferredRasterSceneDescriptorSet(p), p.scene);
  inputs.sources[inputs.sourceCount++] = {
      .source = DeferredDebugOverlaySource::Scene,
      .geometryReady = sceneGeometryReady,
      .drawDiagnosticCube = true,
      .diagnosticCubeObjectIndex = p.scene.diagCubeObjectIndex,
      .draws = debugOverlayDrawLists(p.draws)};

  const bool bimGeometryReady =
      frameDebugGeometryReady(deferredRasterBimSceneDescriptorSet(p),
                              p.bim.scene) &&
      hasBimRenderableGeometry(p);
  const std::array<DeferredDebugOverlaySource, 3> bimSources = {
      DeferredDebugOverlaySource::BimMesh,
      DeferredDebugOverlaySource::BimPointPlaceholders,
      DeferredDebugOverlaySource::BimCurvePlaceholders};
  const auto bimDrawLists = bimSurfaceDrawListSet(p.bim);
  for (uint32_t sourceIndex = 0; sourceIndex < bimSources.size();
       ++sourceIndex) {
    inputs.sources[inputs.sourceCount++] = {
        .source = bimSources[sourceIndex],
        .geometryReady = bimGeometryReady,
        .draws = debugOverlayDrawLists(*bimDrawLists[sourceIndex])};
  }

  return inputs;
}

DeferredDebugOverlayPipelineHandles
deferredDebugOverlayPipelineHandles(const FrameRecordParams &p) {
  return {
      .wireframeDepth = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::WireframeDepth),
      .wireframeNoDepth = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::WireframeNoDepth),
      .wireframeDepthFrontCull = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::WireframeDepthFrontCull),
      .wireframeNoDepthFrontCull = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::WireframeNoDepthFrontCull),
      .objectNormalDebug = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::ObjectNormalDebug),
      .objectNormalDebugFrontCull = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::ObjectNormalDebugFrontCull),
      .objectNormalDebugNoCull = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::ObjectNormalDebugNoCull),
      .geometryDebug = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::GeometryDebug),
      .normalValidation = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::NormalValidation),
      .normalValidationFrontCull = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::NormalValidationFrontCull),
      .normalValidationNoCull = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::NormalValidationNoCull),
      .surfaceNormalLine = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::SurfaceNormalLine),
  };
}

DeferredDebugOverlayGeometryBinding
deferredDebugOverlayGeometryBinding(VkDescriptorSet descriptorSet,
                                    const FrameSceneGeometry &scene) {
  return {.descriptorSet = descriptorSet,
          .vertexSlice = scene.vertexSlice,
          .indexSlice = scene.indexSlice,
          .indexType = scene.indexType};
}

DeferredDebugOverlayDiagnosticGeometry
deferredDebugOverlayDiagnosticGeometry(const SceneController *sceneController) {
  if (sceneController == nullptr) {
    return {};
  }
  return {.vertexSlice = sceneController->diagCubeVertexSlice(),
          .indexSlice = sceneController->diagCubeIndexSlice(),
          .indexCount = sceneController->diagCubeIndexCount()};
}

DeferredDebugOverlayRecordInputs deferredDebugOverlayRecordInputs(
    const FrameRecordParams &p, const DeferredRasterLightingPassServices &services,
    const DeferredDebugOverlayPlan &plan, const DeferredLightingFrameState &lighting) {
  return {
      .plan = &plan,
      .pipelines = deferredDebugOverlayPipelineHandles(p),
      .sceneLayout = deferredRasterPipelineLayout(
          p, DeferredRasterPipelineLayoutId::Scene),
      .wireframeLayout = deferredRasterPipelineLayout(
          p, DeferredRasterPipelineLayoutId::Wireframe),
      .normalValidationLayout = deferredRasterPipelineLayout(
          p, DeferredRasterPipelineLayoutId::NormalValidation),
      .surfaceNormalLayout = deferredRasterPipelineLayout(
          p, DeferredRasterPipelineLayoutId::SurfaceNormal),
      .scene = deferredDebugOverlayGeometryBinding(
          deferredRasterSceneDescriptorSet(p), p.scene),
      .bim = deferredDebugOverlayGeometryBinding(
          deferredRasterBimSceneDescriptorSet(p), p.bim.scene),
      .diagnostic =
          deferredDebugOverlayDiagnosticGeometry(services.sceneController),
      .bindlessPushConstants = p.pushConstants.bindless,
      .wireframePushConstants = p.pushConstants.wireframe,
      .normalValidationPushConstants = p.pushConstants.normalValidation,
      .surfaceNormalPushConstants = p.pushConstants.surfaceNormal,
      .normalValidationSettings = lighting.normalValidationSettings,
      .wireframeColor = lighting.wireframeSettings.color,
      .wireframeIntensity = lighting.wireframeIntensity,
      .wireframeLineWidth = lighting.wireframeSettings.lineWidth,
      .wireframeRasterModeSupported = p.debug.wireframeRasterModeSupported,
      .wireframeWideLinesSupported = p.debug.wireframeWideLinesSupported,
      .debugOverlay = services.debugOverlay};
}

void recordWireframeOverlay(VkCommandBuffer cmd, const FrameRecordParams &p,
                            const DeferredDebugOverlayRecordInputs &inputs,
                            bool depthTest, VkDescriptorSet oitSet) {
  if (!recordWireframeOitOverlay(cmd, p, inputs, depthTest, oitSet))
    (void)recordDeferredDebugOverlayWireframeOverlayCommands(cmd, inputs);
}

bool needsPostReflectionWireframe(const FrameRecordParams &p) {
  const auto &style = p.bim.technicalElevation;
  const bool technicalLines = style.enabled && (style.depthTestLines || !style.hiddenLineOverlay) &&
      deferredRasterPipelineReady(p, style.depthTestLines ? DeferredRasterPipelineId::WireframeDepth
                                                        : DeferredRasterPipelineId::WireframeNoDepth);
  // The frontend publishes editor wireframe settings only for GUI frames.
  const bool editorWireframe = p.debug.wireframe.enabled &&
      p.debug.wireframe.mode == DeferredLightingWireframeMode::Overlay &&
      deferredRasterPipelineReady(p, DeferredRasterPipelineId::WireframeDepth) &&
      deferredRasterPipelineReady(p, DeferredRasterPipelineId::WireframeNoDepth);
  return !p.screenshot.sceneLinear && p.pushConstants.wireframe && (technicalLines || editorWireframe) &&
      screenReflectionDebugView(p.debug.screenReflections) != 0u && !presentsBimTechnicalLines(p);
}

bool needsPostReflectionEditorDiagnostics(const FrameRecordParams &p) {
  if (p.screenshot.sceneLinear || screenReflectionDebugView(p.debug.screenReflections) == 0u)
    return false;
  return (p.debug.geometryOverlay && deferredRasterPipelineReady(p, DeferredRasterPipelineId::GeometryDebug)) ||
      (p.debug.normalValidation.enabled && deferredRasterPipelineReady(p, DeferredRasterPipelineId::NormalValidation));
}

BimLightingOverlayPipelineHandles
bimLightingOverlayPipelineHandles(const FrameRecordParams &p) {
  return {
      .wireframeDepth = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::WireframeDepth),
      .wireframeNoDepth = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::WireframeNoDepth),
      .wireframeDepthFrontCull = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::WireframeDepthFrontCull),
      .wireframeNoDepthFrontCull = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::WireframeNoDepthFrontCull),
      .bimFloorPlanDepth = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::BimFloorPlanDepth),
      .bimFloorPlanNoDepth = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::BimFloorPlanNoDepth),
      .bimPointCloudDepth = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::BimPointCloudDepth),
      .bimCurveDepth = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::BimCurveDepth),
      .bimCurveStrokeDepth = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::BimCurveStrokeDepth),
      .selectionMask = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::SelectionMask),
      .selectionOutline = deferredRasterPipelineHandle(
          p, DeferredRasterPipelineId::SelectionOutline),
  };
}

void syncOverlaySectionPlanePushConstants(
    const FramePushConstantState &pushConstants) {
  const uint32_t enabled = pushConstants.bindless != nullptr
                               ? pushConstants.bindless->sectionPlaneEnabled
                               : 0u;
  const glm::vec4 plane = pushConstants.bindless != nullptr
                              ? pushConstants.bindless->sectionPlane
                              : glm::vec4{0.0f, 1.0f, 0.0f, 0.0f};

  if (pushConstants.wireframe != nullptr) {
    pushConstants.wireframe->sectionPlaneEnabled = enabled;
    pushConstants.wireframe->sectionPlane = plane;
  }
  if (pushConstants.normalValidation != nullptr) {
    pushConstants.normalValidation->sectionPlaneEnabled = enabled;
    pushConstants.normalValidation->sectionPlane = plane;
  }
  if (pushConstants.surfaceNormal != nullptr) {
    pushConstants.surfaceNormal->sectionPlaneEnabled = enabled;
    pushConstants.surfaceNormal->sectionPlane = plane;
  }
}

BimRasterOverlayRecordInputs bimRasterOverlayInputs(
    const FrameRecordParams &p, const DeferredRasterLightingPassServices &services) {
  return {.sceneDescriptorSet = deferredRasterSceneDescriptorSet(p),
         .bimDescriptorSet = deferredRasterBimSceneDescriptorSet(p),
         .extent = services.framebufferExtent,
         .wireframeLayout = deferredRasterPipelineLayout(
             p, DeferredRasterPipelineLayoutId::Wireframe),
         .pipelines = bimLightingOverlayPipelineHandles(p),
         .pointCloudNoDepth = deferredRasterPipelineHandle(
             p, DeferredRasterPipelineId::BimPointCloudNoDepth),
         .curveNoDepth = deferredRasterPipelineHandle(
             p, DeferredRasterPipelineId::BimCurveNoDepth),
         .curveStrokeNoDepth = deferredRasterPipelineHandle(
             p, DeferredRasterPipelineId::BimCurveStrokeNoDepth),
         .capFill = deferredRasterPipelineHandle(
             p, DeferredRasterPipelineId::BimSectionClipCapFill),
         .capHatch = deferredRasterPipelineHandle(
             p, DeferredRasterPipelineId::BimSectionClipCapHatch),
         .wireframePushConstants = p.pushConstants.wireframe,
         .debugOverlay = services.debugOverlay};
}

void transitionBimDisplayAttachments(VkCommandBuffer cmd, VkImage color,
                                     VkImage depth, VkImageLayout depthLayout,
                                     bool hasStencil, bool begin) {
  constexpr auto shaderStages =
      VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
  constexpr auto depthStages =
      VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
  constexpr auto colorStages = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
  constexpr auto depthAccess = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                               VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
  VkImageAspectFlags depthAspects = VK_IMAGE_ASPECT_DEPTH_BIT;
  if (hasStencil)
    depthAspects |= VK_IMAGE_ASPECT_STENCIL_BIT;

  // The reflection dispatch writes SceneColor through storage. LOAD and blending
  // must see those writes, and the depth transition must follow its sampled reads.
  std::array barriers{
      VkImageMemoryBarrier2{
          .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
          .srcStageMask = shaderStages | colorStages,
          .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                           VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                           VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
          .dstStageMask = colorStages,
          .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                           VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
          .oldLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
          .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .image = color,
          .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
      },
      VkImageMemoryBarrier2{
          .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
          .srcStageMask = shaderStages | depthStages,
          .srcAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | depthAccess,
          .dstStageMask = depthStages,
          .dstAccessMask = depthAccess,
          .oldLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL,
          .newLayout = depthLayout,
          .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
          .image = depth,
          .subresourceRange = {depthAspects, 0, 1, 0, 1},
      }};
  if (!begin) {
    for (auto &barrier : barriers) {
      std::swap(barrier.oldLayout, barrier.newLayout);
      std::swap(barrier.srcStageMask, barrier.dstStageMask);
      std::swap(barrier.srcAccessMask, barrier.dstAccessMask);
    }
  }
  const VkDependencyInfo dependency{
      .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .imageMemoryBarrierCount = static_cast<uint32_t>(barriers.size()),
      .pImageMemoryBarriers = barriers.data(),
  };
  vkCmdPipelineBarrier2(cmd, &dependency);
}

} // namespace

bool hasDeferredRasterBimDisplayOverlays(const FrameRecordParams &p) {
  const bool wireframeLayoutReady =
      deferredRasterPipelineLayout(p, DeferredRasterPipelineLayoutId::Wireframe) != VK_NULL_HANDLE;
  if (!needsPostReflectionEditorDiagnostics(p) &&
      !(wireframeLayoutReady && (hasBimRasterDisplayOverlays(p) || needsPostReflectionWireframe(p))))
    return false;
  const auto *lighting = deferredRasterRenderPass(p, DeferredRasterFramebufferId::Lighting);
  const auto *color = deferredRasterImageBinding(p, DeferredRasterImageId::SceneColor);
  const auto *depth = deferredRasterImageBinding(p, DeferredRasterImageId::DepthStencil);
  return lighting && color && color->image && color->view && depth && depth->image && depth->view &&
      lighting->samples == VK_SAMPLE_COUNT_1_BIT && color->samples == lighting->samples &&
      depth->samples == lighting->samples && lighting->colorFormats.size() == 1 &&
      color->format == lighting->colorFormats.front() && depth->format == lighting->depthFormat &&
      color->extent.width && color->extent.height && color->extent.width == depth->extent.width &&
      color->extent.height == depth->extent.height;
}

DeferredRasterLightingPassRecorder::DeferredRasterLightingPassRecorder(
    DeferredRasterLightingPassServices services)
    : services_(services) {}

void DeferredRasterLightingPassRecorder::record(
    VkCommandBuffer cmd, const FrameRecordParams &p, VkDescriptorSet sceneSet,
    const std::array<VkDescriptorSet, 2> &lightingDescriptorSets,
    const std::array<VkDescriptorSet, 4> &transparentDescriptorSets,
    bool deferBimDisplayOverlays, bool oitActive, DeferredLightingPhase phase) const {
  const LightingManager *lightingManager = services_.lightingManager;
  const auto lightingInputs = deferredLightingFrameInputs(p, services_);
  const DeferredLightingFrameState lightingState =
      buildDeferredLightingFrameState(lightingInputs);
  const auto &wireframeSettings = lightingState.wireframeSettings;
  const bool transparentOitEnabled = lightingState.transparentOitEnabled;
  const bool multisample = usesMultisampleOit(p);
  syncOverlaySectionPlanePushConstants(p.pushConstants);
  const DeferredDebugOverlayPlan debugOverlayPlan =
      buildDeferredDebugOverlayPlan(
          deferredDebugOverlayInputs(p, lightingState));

  const VkExtent2D lightingExtent = services_.framebufferExtent;
  const DeferredLightingPassPlan lightingPassPlan =
      buildDeferredLightingPassPlan(lightingExtent);
  auto activeLightingSets = lightingDescriptorSets;
  if (multisample)
    activeLightingSets[0] = deferredRasterDescriptorSet(p, DeferredRasterDescriptorSetId::FrameLightingMsaa);
  const DeferredLightingDescriptorPlan lightingDescriptorPlan =
      buildDeferredLightingDescriptorPlan(
          {.lightingDescriptorSets = activeLightingSets,
           .frameLightingDescriptorSet = activeLightingSets[0],
           .tiledDescriptorSet = deferredRasterTiledLightingDescriptorSet(p),
           .sceneDescriptorSet = sceneSet});

  const auto lightingTarget = multisample ? DeferredRasterFramebufferId::LightingMsaa
                                         : DeferredRasterFramebufferId::Lighting;
  const auto lightingRenderPass = deferredRasterRenderPass(p, lightingTarget);
  if (!lightingRenderPass)
    return;
  // Dynamic rendering keeps the pass description until EndCommands.
  std::optional<container::gpu::RenderingPass> resumedPass;
  if (phase == DeferredLightingPhase::Transparency) {
    auto& pass = resumedPass.emplace(*lightingRenderPass);
    pass.resolves.clear();
    pass.attachments.resize(2);
    auto& color = pass.attachments[0];
    color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color.initialLayout = multisample ? VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL
                                      : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    auto& depth = pass.attachments[pass.depth.attachment];
    depth.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_NONE;
    depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_NONE;
    depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_NONE;
  }
  if (!recordRenderPassBeginCommands(cmd,
          {.renderPass = resumedPass ? &*resumedPass : lightingRenderPass,
           .framebuffer = deferredRasterFramebuffer(p, lightingTarget),
           .renderArea = lightingPassPlan.renderArea, .clearValues = lightingPassPlan.clearValues})) {
    return;
  }
  recordSceneViewportAndScissor(cmd, lightingExtent);

  const auto debugOverlayRecordInputs =
      deferredDebugOverlayRecordInputs(p, services_, debugOverlayPlan, lightingState);

  if (phase != DeferredLightingPhase::Transparency) {
    if (lightingState.wireframeFullMode) {
      (void)recordDeferredDebugOverlayWireframeFullCommands(
          cmd, debugOverlayRecordInputs);
    } else if (lightingState.objectSpaceNormalsEnabled) {
      (void)recordDeferredDebugOverlayObjectNormalCommands(
          cmd, debugOverlayRecordInputs);
    } else if (lightingState.directionalLightingEnabled) {
      (void)recordDeferredDirectionalLightingCommands(
          cmd, {.pipeline = multisample ? deferredRasterMultisampleDirectionalPipeline(p)
                    : deferredRasterPipelineHandle(p, DeferredRasterPipelineId::DirectionalLight),
                .pipelineLayout = deferredRasterPipelineLayout(
                    p, DeferredRasterPipelineLayoutId::Lighting),
                .descriptorSets =
                    lightingDescriptorPlan.directionalLightingDescriptorSets,
                .ddgiDescriptorSet = p.services.ddgiManager
                    ? p.services.ddgiManager->readDescriptors(p.runtime.imageIndex)
                    : p.services.ddgiReadDescriptorSet,
                .ddgiDescriptorsRequired = p.services.ddgiManager == nullptr ||
                    p.services.ddgiManager->descriptorLayout() != VK_NULL_HANDLE});
    }

    const std::vector<container::gpu::PointLightData> *pointLights =
        lightingManager ? &lightingManager->pointLightsSsbo() : nullptr;
    const uint32_t contactVisibilityEnabled =
        p.shadows.shadowSettings.localContactVisibility ? 1u : 0u;
    const uint32_t localShadowEnabled =
        (lightingManager != nullptr &&
         lightingManager->lightingData().localShadowEnabled != 0u &&
         p.shadows.localShadowData != nullptr &&
         p.shadows.localShadowData->counts.w != 0u &&
         p.shadows.localShadowLayerCount != 0u)
            ? 1u
            : 0u;
    const DeferredPointLightingDrawPlan pointLightingPlan =
        buildDeferredPointLightingDrawPlan(
            {.state = lightingState.pointLighting,
             .debugVisualizePointLightStencil =
                 lightingInputs.debugVisualizePointLightStencil,
             .framebufferWidth = lightingExtent.width,
             .framebufferHeight = lightingExtent.height,
             .cameraNear = p.camera.nearPlane,
             .cameraFar = p.camera.farPlane,
             .contactVisibilityEnabled = contactVisibilityEnabled,
             .localShadowEnabled = localShadowEnabled,
             .bounceIntensity =
                 lightingManager ? lightingManager->lightingData().bounceIntensity
                                 : 0.0f,
             .pointLights =
                 pointLights != nullptr
                     ? std::span<const container::gpu::PointLightData>(
                           pointLights->data(), pointLights->size())
                     : std::span<const container::gpu::PointLightData>{},
             .lightVolumeIndexCount =
                 lightingManager ? lightingManager->lightVolumeIndexCount()
                                 : 0u});

    (void)recordDeferredPointLightingCommands(
        cmd, {.plan = &pointLightingPlan,
              .tiledPointLightPipeline = multisample ? deferredRasterMultisampleTiledPipeline(p)
                  : deferredRasterPipelineHandle(p, DeferredRasterPipelineId::TiledPointLight),
              .stencilVolumePipeline = deferredRasterPipelineHandle(
                  p, DeferredRasterPipelineId::StencilVolume),
              .pointLightPipeline = deferredRasterPipelineHandle(
                  p, DeferredRasterPipelineId::PointLight),
              .pointLightStencilDebugPipeline = deferredRasterPipelineHandle(
                  p, DeferredRasterPipelineId::PointLightStencilDebug),
              .lightingLayout = deferredRasterPipelineLayout(
                  p, DeferredRasterPipelineLayoutId::Lighting),
              .tiledLightingLayout = deferredRasterPipelineLayout(
                  p, DeferredRasterPipelineLayoutId::TiledLighting),
              .pointLightingDescriptorSets =
                  lightingDescriptorPlan.pointLightingDescriptorSets,
              .tiledLightingDescriptorSets =
                  lightingDescriptorPlan.tiledLightingDescriptorSets,
              .ddgiDescriptorSet = p.services.ddgiManager
                  ? p.services.ddgiManager->readDescriptors(p.runtime.imageIndex)
                  : p.services.ddgiReadDescriptorSet,
              .ddgiDescriptorsRequired = p.services.ddgiManager == nullptr ||
                  p.services.ddgiManager->descriptorLayout() != VK_NULL_HANDLE,
              .framebufferExtent = lightingExtent,
              .lightPushConstants = p.pushConstants.light,
              .lightingManager = lightingManager,
              .imageIndex = p.runtime.imageIndex});
  }

  if (phase == DeferredLightingPhase::Opaque) {
    static_cast<void>(recordRenderPassEndCommands(cmd));
    return;
  }

  if (transparentOitEnabled) {
    constexpr auto technique = RenderTechniqueId::DeferredRaster;
    const auto transparent = multisample ? p.pipelineHandle(technique, "transparent-msaa")
        : deferredRasterPipelineHandle(p, DeferredRasterPipelineId::Transparent);
    const auto frontCull = multisample ? p.pipelineHandle(technique, "transparent-msaa-front-cull")
        : deferredRasterPipelineHandle(p, DeferredRasterPipelineId::TransparentFrontCull);
    const auto noCull = multisample ? p.pipelineHandle(technique, "transparent-msaa-no-cull")
        : deferredRasterPipelineHandle(p, DeferredRasterPipelineId::TransparentNoCull);
    const bool drawBimTransparent = hasBimTransparentGeometry(p);
    const std::array<VkDescriptorSet, 1> bimDescriptorSets = {
        deferredRasterBimSceneDescriptorSet(p)};
    const BimSurfacePassPlan bimTransparentPlan = buildBimSurfaceFramePassPlan(
        {.kind = BimSurfacePassKind::TransparentLighting,
         .passReady = drawBimTransparent,
         .draws = bimSurfaceFramePassDrawSources(p.bim),
         .geometry = {.descriptorSets = bimDescriptorSets,
                      .vertexSlice = p.bim.scene.vertexSlice,
                      .indexSlice = p.bim.scene.indexSlice,
                      .indexType = p.bim.scene.indexType},
         .pipelines = {.singleSided = transparent},
         .pushConstants = p.pushConstants.bindless,
         .semanticColorMode = p.bim.semanticColorMode});
    const SceneTransparentDrawPlan transparentPlan =
        buildSceneTransparentDrawPlan(sceneTransparentDrawLists(p.draws));
    (void)recordDeferredTransparentOitCommands(
        cmd,
        {.scenePlan = &transparentPlan,
         .bimPlan = &bimTransparentPlan,
         .descriptorSets = transparentDescriptorSets,
         .scene = {.descriptorSet = deferredRasterSceneDescriptorSet(p),
                   .vertexSlice = p.scene.vertexSlice,
                   .indexSlice = p.scene.indexSlice,
                   .indexType = p.scene.indexType},
         .bim = {.descriptorSet = deferredRasterBimSceneDescriptorSet(p),
                 .vertexSlice = p.bim.scene.vertexSlice,
                 .indexSlice = p.bim.scene.indexSlice,
                 .indexType = p.bim.scene.indexType},
         .pipelines = {.primary = transparent, .frontCull = frontCull, .noCull = noCull},
         .pipelineLayout = deferredRasterPipelineLayout(
             p, DeferredRasterPipelineLayoutId::Transparent),
         .pushConstants = *p.pushConstants.bindless,
         .debugOverlay = services_.debugOverlay,
         .bimManager = p.services.bimManager});
  }

  if (multisample) {
    if (oitActive && services_.debugOverlay) {
      const auto oitSet = deferredRasterDescriptorSet(p, DeferredRasterDescriptorSetId::Oit);
      recordMultisampleBimOverlays(cmd, p, oitSet, *services_.debugOverlay);
      if (hasMultisampleRasterEditorDiagnosticDraws(p)) {
        // Keep opaque face tint in OIT when SSR will replace the underlying RGB.
        const bool sortOpaqueTint = services_.screenReflectionsPassActive && needsPostReflectionEditorDiagnostics(p);
        recordMultisampleRasterEditorDiagnostics(cmd, p, debugOverlayRecordInputs, oitSet, sortOpaqueTint);
      }
      if (lightingState.wireframeOverlayMode && hasMultisampleRasterWireframeOverlayDraws(p))
        (void)recordWireframeOitOverlay(cmd, p, debugOverlayRecordInputs, wireframeSettings.depthTest, oitSet, true);
    }
    static_cast<void>(recordRenderPassEndCommands(cmd));
    finishDeferredResolvedDepth(cmd, p);
    return;
  }

  auto bimOverlays = bimRasterOverlayInputs(p, services_);
  if (oitActive && transparentOitEnabled)
    bimOverlays.nativeOitSet = deferredRasterDescriptorSet(p, DeferredRasterDescriptorSetId::Oit);
  const bool deferEditorDiagnostics = deferBimDisplayOverlays && needsPostReflectionEditorDiagnostics(p);
  if (!deferEditorDiagnostics)
    recordRasterEditorDiagnostics(cmd, p, debugOverlayRecordInputs, bimOverlays.nativeOitSet);
  // SSR diagnostics replace scene color. Draw wireframe overlays in the
  // post-reflection scope, where depth testing uses the resolved opaque depth.
  const bool deferWireframe = deferBimDisplayOverlays && needsPostReflectionWireframe(p);
  if (lightingState.wireframeOverlayMode && !deferWireframe && !presentsBimTechnicalLines(p))
    recordWireframeOverlay(cmd, p, debugOverlayRecordInputs,
                           wireframeSettings.depthTest, bimOverlays.nativeOitSet);

  recordBimRasterOverlays(cmd, p, bimOverlays,
      deferBimDisplayOverlays ? BimRasterOverlayPhase::Native : BimRasterOverlayPhase::All);

  static_cast<void>(recordRenderPassEndCommands(cmd));
}

void DeferredRasterLightingPassRecorder::recordBimDisplayOverlays(
    VkCommandBuffer cmd, const FrameRecordParams &p, bool oitActive) const {
  if (!hasDeferredRasterBimDisplayOverlays(p))
    return;

  const auto *lighting = deferredRasterRenderPass(p, DeferredRasterFramebufferId::Lighting);
  const auto &color = *deferredRasterImageBinding(p, DeferredRasterImageId::SceneColor);
  const auto &depth = *deferredRasterImageBinding(p, DeferredRasterImageId::DepthStencil);
  const bool hasStencil = lighting->stencilFormat != VK_FORMAT_UNDEFINED;
  const auto depthLayout = hasStencil
      ? VK_IMAGE_LAYOUT_DEPTH_READ_ONLY_STENCIL_ATTACHMENT_OPTIMAL
      : VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
  const VkExtent2D extent{color.extent.width, color.extent.height};
  const VkRenderingAttachmentInfo colorAttachment{
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = color.view,
      .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
  };
  const VkRenderingAttachmentInfo depthAttachment{
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = depth.view,
      .imageLayout = depthLayout,
      .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
      .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
  };
  const VkRenderingAttachmentInfo stencilAttachment{
      .sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = depth.view,
      .imageLayout = depthLayout,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR,
      .storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
      .clearValue = VkClearValue{.depthStencil = {0.0f, 0u}},
  };
  const VkRenderingInfo rendering{
      .sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = {{0, 0}, extent},
      .layerCount = 1,
      .viewMask = lighting->viewMask,
      .colorAttachmentCount = 1,
      .pColorAttachments = &colorAttachment,
      .pDepthAttachment = &depthAttachment,
      .pStencilAttachment = hasStencil ? &stencilAttachment : nullptr,
  };

  transitionBimDisplayAttachments(cmd, color.image, depth.image, depthLayout, hasStencil, true);
  vkCmdBeginRendering(cmd, &rendering);
  recordSceneViewportAndScissor(cmd, extent);
  syncOverlaySectionPlanePushConstants(p.pushConstants);
  auto overlays = bimRasterOverlayInputs(p, services_);
  if (oitActive)
    overlays.nativeOitSet = deferredRasterDescriptorSet(p, DeferredRasterDescriptorSetId::Oit);
  const bool recordDiagnostics = needsPostReflectionEditorDiagnostics(p);
  const bool recordWireframe = needsPostReflectionWireframe(p);
  if (recordDiagnostics || recordWireframe) {
    const auto lightingState = buildDeferredLightingFrameState(deferredLightingFrameInputs(p, services_));
    const auto plan = buildDeferredDebugOverlayPlan(deferredDebugOverlayInputs(p, lightingState));
    const auto inputs = deferredDebugOverlayRecordInputs(p, services_, plan, lightingState);
    if (recordDiagnostics)
      recordRasterEditorDiagnostics(cmd, p, inputs, overlays.nativeOitSet);
    if (recordWireframe && lightingState.wireframeOverlayMode)
      recordWireframeOverlay(cmd, p, inputs, lightingState.wireframeSettings.depthTest, overlays.nativeOitSet);
  }
  recordBimRasterOverlays(cmd, p, overlays, BimRasterOverlayPhase::Display);
  vkCmdEndRendering(cmd);
  transitionBimDisplayAttachments(cmd, color.image, depth.image, depthLayout, hasStencil, false);
}

} // namespace container::renderer
