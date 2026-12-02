#include "Container/renderer/forward/ForwardRasterLightingPassRecorder.h"

#include "Container/renderer/bim/BimLightingOverlayRecorder.h"
#include "Container/renderer/bim/BimPrimitivePassRecorder.h"
#include "Container/renderer/bim/BimSurfaceRasterPassRecorder.h"
#include "Container/renderer/core/RenderPassScopeRecorder.h"
#include "Container/renderer/culling/GpuCullManager.h"
#include "Container/renderer/debug/DebugOverlayRenderer.h"
#include "Container/renderer/deferred/DeferredRasterDebugOverlayRecorder.h"
#include "Container/renderer/deferred/DeferredRasterFrameState.h"
#include "Container/renderer/deferred/DeferredRasterLighting.h"
#include "Container/renderer/effects/OitManager.h"
#include "Container/renderer/effects/ScreenReflectionPass.h"
#include "Container/renderer/forward/ForwardRasterPipelineBridge.h"
#include "Container/renderer/forward/ForwardRasterResourceBridge.h"
#include "Container/renderer/raytracing/RayShadowManager.h"
#include "Container/renderer/lighting/DdgiManager.h"
#include "Container/renderer/scene/SceneOpaqueDrawPlanner.h"
#include "Container/renderer/scene/SceneOpaqueDrawRecorder.h"
#include "Container/renderer/scene/SceneTransparentDrawPlanner.h"
#include "Container/renderer/scene/SceneTransparentDrawRecorder.h"
#include "Container/renderer/scene/SceneViewport.h"

#include <algorithm>
#include <array>
#include <span>
#include <vector>

namespace container::renderer {

namespace {

[[nodiscard]] RenderPassReadiness ready() { return {}; }

[[nodiscard]] RenderPassReadiness notNeeded() {
  RenderPassReadiness readiness{};
  readiness.ready = false;
  readiness.skipReason = RenderPassSkipReason::NotNeeded;
  return readiness;
}

[[nodiscard]] RenderPassReadiness missing(RenderResourceId resource) {
  RenderPassReadiness readiness{};
  readiness.ready = false;
  readiness.skipReason = RenderPassSkipReason::MissingResource;
  readiness.blockingResource = resource;
  return readiness;
}

[[nodiscard]] SceneOpaqueDrawLists sceneOpaqueDrawLists(
    const FrameDrawLists& draws) {
  return {.aggregate = draws.opaqueDrawCommands,
          .singleSided = draws.opaqueSingleSidedDrawCommands,
          .windingFlipped = draws.opaqueWindingFlippedDrawCommands,
          .doubleSided = draws.opaqueDoubleSidedDrawCommands};
}

[[nodiscard]] SceneTransparentDrawLists sceneTransparentDrawLists(
    const FrameDrawLists& draws) {
  return {.aggregate = draws.transparentDrawCommands,
          .singleSided = draws.transparentSingleSidedDrawCommands,
          .windingFlipped = draws.transparentWindingFlippedDrawCommands,
          .doubleSided = draws.transparentDoubleSidedDrawCommands};
}

[[nodiscard]] BimSurfaceDrawLists bimSurfaceDrawLists(
    const FrameDrawLists& draws) {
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

[[nodiscard]] BimSurfaceFramePassDrawSources bimSurfaceDrawSources(
    const FrameBimResources& bim) {
  return {.mesh = bimSurfaceDrawLists(bim.draws),
          .pointPlaceholders = bimSurfaceDrawLists(bim.pointDraws),
          .curvePlaceholders = bimSurfaceDrawLists(bim.curveDraws),
          .opaqueMeshDrawsUseGpuVisibility =
              bim.opaqueMeshDrawsUseGpuVisibility,
          .transparentMeshDrawsUseGpuVisibility =
              bim.transparentMeshDrawsUseGpuVisibility};
}

[[nodiscard]] bool hasSceneOpaqueDraws(const FrameRecordParams& p) {
  return hasDrawCommands(p.draws.opaqueDrawCommands) ||
         hasDrawCommands(p.draws.opaqueSingleSidedDrawCommands) ||
         hasDrawCommands(p.draws.opaqueWindingFlippedDrawCommands) ||
         hasDrawCommands(p.draws.opaqueDoubleSidedDrawCommands);
}

[[nodiscard]] bool hasSceneTransparentDraws(const FrameRecordParams& p) {
  return hasDrawCommands(p.draws.transparentDrawCommands) ||
         hasDrawCommands(p.draws.transparentSingleSidedDrawCommands) ||
         hasDrawCommands(p.draws.transparentWindingFlippedDrawCommands) ||
         hasDrawCommands(p.draws.transparentDoubleSidedDrawCommands);
}

[[nodiscard]] bool hasBimOpaqueDraws(const FrameBimResources& bim) {
  const BimSurfaceFramePassDrawSources sources = bimSurfaceDrawSources(bim);
  return hasBimSurfaceOpaqueDrawCommands(sources.mesh) ||
         hasBimSurfaceOpaqueDrawCommands(sources.pointPlaceholders) ||
         hasBimSurfaceOpaqueDrawCommands(sources.curvePlaceholders);
}

[[nodiscard]] bool hasBimTransparentDraws(const FrameBimResources& bim) {
  const BimSurfaceFramePassDrawSources sources = bimSurfaceDrawSources(bim);
  return hasBimSurfaceTransparentDrawCommands(sources.mesh) ||
         hasBimSurfaceTransparentDrawCommands(sources.pointPlaceholders) ||
         hasBimSurfaceTransparentDrawCommands(sources.curvePlaceholders);
}

[[nodiscard]] bool hasAnyDraws(const FrameRecordParams& p) {
  return hasSceneOpaqueDraws(p) || hasSceneTransparentDraws(p) ||
         hasBimOpaqueDraws(p.bim) || hasBimTransparentDraws(p.bim) ||
         hasForwardRasterNativePrimitiveDraws(p);
}

[[nodiscard]] BimPrimitivePassDrawLists
primitiveDrawLists(const FrameDrawLists &draws) {
  return {.opaqueDrawCommands = draws.opaqueDrawCommands,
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
              draws.transparentDoubleSidedDrawCommands};
}

[[nodiscard]] bool hasNativePoints(const FrameRecordParams &p) {
  return p.bim.primitivePasses.pointCloud.enabled &&
         hasBimPrimitivePassDrawCommands(
             primitiveDrawLists(p.bim.nativePointDraws));
}

[[nodiscard]] bool hasNativeCurves(const FrameRecordParams &p) {
  return p.bim.primitivePasses.curves.enabled &&
         hasBimPrimitivePassDrawCommands(
             primitiveDrawLists(p.bim.nativeCurveDraws));
}

[[nodiscard]] bool hasNativeCurveStrokes(const FrameRecordParams &p) {
  return p.bim.primitivePasses.curves.enabled &&
         hasBimPrimitivePassDrawCommands(
             primitiveDrawLists(p.bim.nativeCurveStrokeDraws));
}

[[nodiscard]] bool hasSceneGeometry(const FrameRecordParams& p) {
  return p.pushConstants.bindless != nullptr &&
         p.scene.vertexSlice.buffer != VK_NULL_HANDLE &&
         p.scene.indexSlice.buffer != VK_NULL_HANDLE &&
         forwardRasterDescriptorSetReady(p, ForwardRasterDescriptorSetId::Scene);
}

[[nodiscard]] bool hasBimGeometry(const FrameRecordParams& p) {
  return p.pushConstants.bindless != nullptr &&
         p.bim.scene.vertexSlice.buffer != VK_NULL_HANDLE &&
         p.bim.scene.indexSlice.buffer != VK_NULL_HANDLE &&
         forwardRasterDescriptorSetReady(p,
                                         ForwardRasterDescriptorSetId::BimScene);
}

void recordForwardEditorOverlays(
    VkCommandBuffer cmd, const FrameRecordParams &p,
    const BimRasterOverlayRecordInputs &overlay, bool multisample,
    bool sortOpaqueTint) {
  const auto &style = p.bim.technicalElevation;
  const auto &debug = p.debug;
  if (p.runtime.activeTechnique != RenderTechniqueId::ForwardRaster ||
      p.screenshot.sceneLinear || (!style.enabled && !debug.wireframe.enabled &&
      !debug.geometryOverlay && !debug.normalValidation.enabled)) {
    return;
  }

  const auto &wireframePipelines = overlay.pipelines;
  const auto pipeline = [&p](ForwardRasterPipelineId id) {
    return forwardRasterPipelineHandle(p, id);
  };
  const DeferredDebugOverlayPipelineHandles pipelines{
      .wireframeDepth = wireframePipelines.wireframeDepth,
      .wireframeNoDepth = wireframePipelines.wireframeNoDepth,
      .wireframeDepthFrontCull = wireframePipelines.wireframeDepthFrontCull,
      .wireframeNoDepthFrontCull = wireframePipelines.wireframeNoDepthFrontCull,
      .geometryDebug = pipeline(ForwardRasterPipelineId::GeometryDebug),
      .normalValidation = pipeline(ForwardRasterPipelineId::NormalValidation),
      .normalValidationFrontCull = pipeline(ForwardRasterPipelineId::NormalValidationFrontCull),
      .normalValidationNoCull = pipeline(ForwardRasterPipelineId::NormalValidationNoCull),
      .surfaceNormalLine = pipeline(ForwardRasterPipelineId::SurfaceNormalLine)};
  const auto state = buildDeferredLightingFrameState(
      {.guiAvailable = true,
       .wireframeSupported = true,
       .wireframeWideLinesSupported = debug.wireframeWideLinesSupported,
       .wireframeSettings = debug.wireframe,
       .bimTechnicalElevation = {.enabled = style.enabled,
                                 .hiddenLineOverlay = style.hiddenLineOverlay,
                                 .depthTestLines = style.depthTestLines,
                                 .lineColor = style.lineColor,
                                 .lineWidth = style.lineWidth,
                                 .overlayIntensity = style.overlayIntensity},
       .normalValidationSettings = debug.normalValidation,
       .geometryOverlayRequested = debug.geometryOverlay,
       .pipelines = {.wireframeDepth = pipelines.wireframeDepth != VK_NULL_HANDLE,
                     .wireframeNoDepth = pipelines.wireframeNoDepth != VK_NULL_HANDLE,
                     .normalValidation = pipelines.normalValidation != VK_NULL_HANDLE,
                     .surfaceNormalLine = pipelines.surfaceNormalLine != VK_NULL_HANDLE,
                     .geometryDebug = pipelines.geometryDebug != VK_NULL_HANDLE}});

  const auto &wireframe = state.wireframeSettings;
  const bool bimReady = hasBimGeometry(p);
  const auto plan = buildDeferredDebugOverlayPlan(
      {.frameState = {.wireframeFullMode = state.wireframeFullMode,
                      .wireframeOverlayMode = state.wireframeOverlayMode,
                      .geometryOverlayEnabled = state.geometryOverlayEnabled,
                      .normalValidationEnabled = state.normalValidationEnabled,
                      .surfaceNormalLinesEnabled = state.surfaceNormalLinesEnabled,
                      .wireframeDepthTest = wireframe.depthTest,
                      .wireframeLineWidth = wireframe.lineWidth,
                      .surfaceNormalLineWidth = state.surfaceNormalLineWidth},
       .pipelines = {
           .wireframeDepth = pipelines.wireframeDepth != VK_NULL_HANDLE,
           .wireframeNoDepth = pipelines.wireframeNoDepth != VK_NULL_HANDLE,
           .wireframeDepthFrontCull =
               pipelines.wireframeDepthFrontCull != VK_NULL_HANDLE,
           .wireframeNoDepthFrontCull =
               pipelines.wireframeNoDepthFrontCull != VK_NULL_HANDLE,
           .geometryDebug = pipelines.geometryDebug != VK_NULL_HANDLE,
           .normalValidation = pipelines.normalValidation != VK_NULL_HANDLE,
           .normalValidationFrontCull = pipelines.normalValidationFrontCull != VK_NULL_HANDLE,
           .normalValidationNoCull = pipelines.normalValidationNoCull != VK_NULL_HANDLE,
           .surfaceNormalLine = pipelines.surfaceNormalLine != VK_NULL_HANDLE},
       .bindlessPushConstantsReady = p.pushConstants.bindless != nullptr,
       .wireframePushConstantsReady = overlay.wireframePushConstants != nullptr,
       .normalValidationPushConstantsReady = p.pushConstants.normalValidation != nullptr,
       .surfaceNormalPushConstantsReady = p.pushConstants.surfaceNormal != nullptr,
       .sources = {{{.source = DeferredDebugOverlaySource::Scene,
                     .geometryReady = hasSceneGeometry(p),
                     .draws = debugOverlayDrawLists(p.draws)},
                    {.source = DeferredDebugOverlaySource::BimMesh,
                     .geometryReady = bimReady,
                     .draws = debugOverlayDrawLists(p.bim.draws)},
                    {.source = DeferredDebugOverlaySource::BimPointPlaceholders,
                     .geometryReady = bimReady,
                     .draws = debugOverlayDrawLists(p.bim.pointDraws)},
                    {.source = DeferredDebugOverlaySource::BimCurvePlaceholders,
                     .geometryReady = bimReady,
                     .draws = debugOverlayDrawLists(p.bim.curveDraws)}}},
       .sourceCount = kDeferredDebugOverlaySourceCapacity});

  NormalValidationPushConstants normalPush;
  SurfaceNormalPushConstants surfacePush;
  if (p.pushConstants.normalValidation) {
    normalPush = *p.pushConstants.normalValidation;
    normalPush.sectionPlaneEnabled = overlay.wireframePushConstants->sectionPlaneEnabled;
    normalPush.sectionPlane = overlay.wireframePushConstants->sectionPlane;
  }
  if (p.pushConstants.surfaceNormal) {
    surfacePush = *p.pushConstants.surfaceNormal;
    surfacePush.sectionPlaneEnabled = overlay.wireframePushConstants->sectionPlaneEnabled;
    surfacePush.sectionPlane = overlay.wireframePushConstants->sectionPlane;
  }
  const DeferredDebugOverlayRecordInputs inputs{
       .plan = &plan,
       .pipelines = pipelines,
       .sceneLayout = forwardRasterPipelineLayout(p, ForwardRasterPipelineLayoutId::Scene),
       .wireframeLayout = overlay.wireframeLayout,
       .normalValidationLayout = forwardRasterPipelineLayout(p, ForwardRasterPipelineLayoutId::NormalValidation),
       .surfaceNormalLayout = forwardRasterPipelineLayout(p, ForwardRasterPipelineLayoutId::SurfaceNormal),
       .scene = {.descriptorSet = overlay.sceneDescriptorSet,
                 .vertexSlice = p.scene.vertexSlice,
                 .indexSlice = p.scene.indexSlice,
                 .indexType = p.scene.indexType},
       .bim = {.descriptorSet = overlay.bimDescriptorSet,
               .vertexSlice = p.bim.scene.vertexSlice,
               .indexSlice = p.bim.scene.indexSlice,
               .indexType = p.bim.scene.indexType},
       .bindlessPushConstants = p.pushConstants.bindless,
       .wireframePushConstants = overlay.wireframePushConstants,
       .normalValidationPushConstants = p.pushConstants.normalValidation ? &normalPush : nullptr,
       .surfaceNormalPushConstants = p.pushConstants.surfaceNormal ? &surfacePush : nullptr,
       .normalValidationSettings = state.normalValidationSettings,
       .wireframeColor = wireframe.color,
       .wireframeIntensity = state.wireframeIntensity,
       .wireframeLineWidth = wireframe.lineWidth,
       .wireframeRasterModeSupported = p.debug.wireframeRasterModeSupported,
       .wireframeWideLinesSupported = p.debug.wireframeWideLinesSupported,
       .debugOverlay = overlay.debugOverlay};
  if (multisample) {
    if (hasMultisampleRasterEditorDiagnosticDraws(p))
      recordMultisampleRasterEditorDiagnostics(cmd, p, inputs, overlay.nativeOitSet, sortOpaqueTint);
    if (state.wireframeOverlayMode && hasMultisampleRasterWireframeOverlayDraws(p))
      (void)recordWireframeOitOverlay(cmd, p, inputs, wireframe.depthTest, overlay.nativeOitSet, true);
    return;
  }
  if (state.wireframeFullMode)
    (void)recordDeferredDebugOverlayWireframeFullCommands(cmd, inputs);
  recordRasterEditorDiagnostics(cmd, p, inputs, overlay.nativeOitSet);
  if (state.wireframeOverlayMode && !presentsBimTechnicalLines(p) &&
      !recordWireframeOitOverlay(cmd, p, inputs, wireframe.depthTest, overlay.nativeOitSet))
    (void)recordDeferredDebugOverlayWireframeOverlayCommands(cmd, inputs);
}

void recordForwardBimOverlays(VkCommandBuffer cmd, const FrameRecordParams &p,
                              const DebugOverlayRenderer &debugOverlay,
                              VkExtent2D extent, VkDescriptorSet nativeOitSet,
                              bool multisample = false,
                              bool sortOpaqueTint = false) {
  if (p.pushConstants.wireframe == nullptr) {
    return;
  }

  WireframePushConstants pushConstants = *p.pushConstants.wireframe;
  if (p.pushConstants.bindless != nullptr) {
    pushConstants.sectionPlaneEnabled =
        p.pushConstants.bindless->sectionPlaneEnabled;
    pushConstants.sectionPlane = p.pushConstants.bindless->sectionPlane;
  }

  const auto pipeline = [&p](ForwardRasterPipelineId id) {
    return forwardRasterPipelineHandle(p, id);
  };
  const BimRasterOverlayRecordInputs overlay{
      .sceneDescriptorSet =
          forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::Scene),
      .bimDescriptorSet =
          forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::BimScene),
      .extent = extent,
      .wireframeLayout = forwardRasterPipelineLayout(
          p, ForwardRasterPipelineLayoutId::Wireframe),
      .pipelines = {
          .wireframeDepth = pipeline(ForwardRasterPipelineId::WireframeDepth),
          .wireframeNoDepth = pipeline(ForwardRasterPipelineId::WireframeNoDepth),
          .wireframeDepthFrontCull =
              pipeline(ForwardRasterPipelineId::WireframeDepthFrontCull),
          .wireframeNoDepthFrontCull =
              pipeline(ForwardRasterPipelineId::WireframeNoDepthFrontCull),
          .bimFloorPlanDepth = pipeline(ForwardRasterPipelineId::BimFloorPlanDepth),
          .bimFloorPlanNoDepth =
              pipeline(ForwardRasterPipelineId::BimFloorPlanNoDepth),
          .bimPointCloudDepth = pipeline(ForwardRasterPipelineId::BimPointCloudDepth),
          .bimCurveDepth = pipeline(ForwardRasterPipelineId::BimCurveDepth),
          .bimCurveStrokeDepth =
              pipeline(ForwardRasterPipelineId::BimCurveStrokeDepth),
          .selectionMask = pipeline(ForwardRasterPipelineId::SelectionMask),
          .selectionOutline = pipeline(ForwardRasterPipelineId::SelectionOutline)},
      .pointCloudNoDepth = pipeline(ForwardRasterPipelineId::BimPointCloudNoDepth),
      .curveNoDepth = pipeline(ForwardRasterPipelineId::BimCurveNoDepth),
      .curveStrokeNoDepth =
          pipeline(ForwardRasterPipelineId::BimCurveStrokeNoDepth),
      .capFill = pipeline(ForwardRasterPipelineId::BimSectionClipCapFill),
      .capHatch = pipeline(ForwardRasterPipelineId::BimSectionClipCapHatch),
      .wireframePushConstants = &pushConstants,
      .debugOverlay = &debugOverlay,
      .nativeOitSet = nativeOitSet};

  recordForwardEditorOverlays(cmd, p, overlay, multisample, sortOpaqueTint);
  if (!multisample)
    recordBimRasterOverlays(cmd, p, overlay);
}

[[nodiscard]] bool hasLightingFramebuffer(const FrameRecordParams& p,
                                         ForwardRasterFramebufferId id) {
  const FrameFramebufferBinding* binding =
      forwardRasterFramebufferBinding(p, id);
  return binding != nullptr && binding->framebuffer != VK_NULL_HANDLE &&
         binding->renderPass != VK_NULL_HANDLE && binding->extent.width > 0u &&
         binding->extent.height > 0u;
}

[[nodiscard]] bool hasForwardLightSets(const FrameRecordParams& p) {
  return forwardRasterDescriptorSetReady(p, ForwardRasterDescriptorSetId::Light) &&
         forwardRasterDescriptorSetReady(
             p, ForwardRasterDescriptorSetId::FrameLighting);
}

[[nodiscard]] bool hasForwardTransparentSets(const FrameRecordParams& p) {
  return hasForwardLightSets(p) &&
         forwardRasterDescriptorSetReady(p, ForwardRasterDescriptorSetId::Oit);
}

[[nodiscard]] bool usesForwardRayQueries(const FrameRecordParams& p) {
  return p.services.rayShadowManager != nullptr &&
         p.services.rayShadowManager->active();
}

[[nodiscard]] std::array<ForwardRasterPipelineId, 3>
forwardOpaquePipelineIds(const FrameRecordParams& p, bool reflectionInputs = false) {
  if (reflectionInputs) {
    if (usesForwardRayQueries(p)) {
      return {ForwardRasterPipelineId::ForwardOpaqueSsrRay,
              ForwardRasterPipelineId::ForwardOpaqueSsrRayFrontCull,
              ForwardRasterPipelineId::ForwardOpaqueSsrRayNoCull};
    }
    return {ForwardRasterPipelineId::ForwardOpaqueSsr,
            ForwardRasterPipelineId::ForwardOpaqueSsrFrontCull,
            ForwardRasterPipelineId::ForwardOpaqueSsrNoCull};
  }
  if (usesForwardRayQueries(p)) {
    return {ForwardRasterPipelineId::ForwardOpaqueRay,
            ForwardRasterPipelineId::ForwardOpaqueRayFrontCull,
            ForwardRasterPipelineId::ForwardOpaqueRayNoCull};
  }
  return {ForwardRasterPipelineId::ForwardOpaque,
          ForwardRasterPipelineId::ForwardOpaqueFrontCull,
          ForwardRasterPipelineId::ForwardOpaqueNoCull};
}

[[nodiscard]] VkPipelineLayout
forwardOpaquePipelineLayout(const FrameRecordParams& p) {
  return forwardRasterPipelineLayout(
      p, usesForwardRayQueries(p) ? ForwardRasterPipelineLayoutId::ForwardRay
                                 : ForwardRasterPipelineLayoutId::Transparent);
}

[[nodiscard]] bool hasForwardOpaquePipeline(const FrameRecordParams& p) {
  const auto ids = forwardOpaquePipelineIds(p);
  return forwardOpaquePipelineLayout(p) != VK_NULL_HANDLE &&
         forwardRasterPipelineReady(p, ids[0]) &&
         forwardRasterPipelineReady(p, ids[1]) &&
         forwardRasterPipelineReady(p, ids[2]);
}

[[nodiscard]] bool hasForwardTransparentPipelines(const FrameRecordParams& p) {
  return forwardRasterPipelineReady(p, ForwardRasterPipelineId::Transparent) &&
         forwardRasterPipelineReady(p,
                                    ForwardRasterPipelineId::TransparentFrontCull) &&
         forwardRasterPipelineReady(p,
                                    ForwardRasterPipelineId::TransparentNoCull);
}

[[nodiscard]] std::array<VkClearValue, 2> lightingClearValues() {
  std::array<VkClearValue, 2> clearValues{};
  clearValues[0].color = {{0.0f, 0.0f, 0.0f, 0.0f}};
  clearValues[1].depthStencil = {0.0f, 0u};
  return clearValues;
}

[[nodiscard]] container::gpu::BindlessPushConstants bindlessPushConstants(
    const FrameRecordParams& p) {
  return p.pushConstants.bindless != nullptr
             ? *p.pushConstants.bindless
             : container::gpu::BindlessPushConstants{};
}

[[nodiscard]] std::array<VkDescriptorSet, 4> forwardDescriptorSets(
    const FrameRecordParams& p, ForwardRasterDescriptorSetId sceneSet) {
  return {forwardRasterDescriptorSet(p, sceneSet),
          forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::Light),
          forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::Oit),
          forwardRasterDescriptorSet(p,
                                     ForwardRasterDescriptorSetId::FrameLighting)};
}

[[nodiscard]] std::array<VkDescriptorSet, 2> forwardOpaqueDescriptorSets(
    const FrameRecordParams& p, ForwardRasterDescriptorSetId sceneSet) {
  return {forwardRasterDescriptorSet(p, sceneSet),
          forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::Light)};
}

void bindForwardOpaqueLightingSets(VkCommandBuffer cmd, VkPipelineLayout layout,
                                   const FrameRecordParams& p) {
  const VkDescriptorSet lightSet =
      forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::Light);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1u, 1u,
                          &lightSet, 0u, nullptr);

  const VkDescriptorSet frameLightingSet = forwardRasterDescriptorSet(
      p, ForwardRasterDescriptorSetId::FrameLighting);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 3u, 1u,
                          &frameLightingSet, 0u, nullptr);
  const VkDescriptorSet ddgiSet =
      p.services.ddgiManager
          ? p.services.ddgiManager->readDescriptors(p.runtime.imageIndex)
          : p.services.ddgiReadDescriptorSet;
  if (p.services.ddgiManager == nullptr ||
      p.services.ddgiManager->descriptorLayout() != VK_NULL_HANDLE)
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 4u, 1u,
                            &ddgiSet, 0u, nullptr);
  if (usesForwardRayQueries(p) && layout == forwardOpaquePipelineLayout(p)) {
    const VkDescriptorSet traceSet =
        p.services.rayShadowManager->traceDescriptorSet(p.runtime.imageIndex);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 2u, 1u,
                            &traceSet, 0u, nullptr);
  }
}

void recordSceneOpaque(VkCommandBuffer cmd, const FrameRecordParams& p,
                       VkPipelineLayout layout,
                       const std::array<ForwardRasterPipelineId, 3>& pipelineIds,
                       const DebugOverlayRenderer& debugOverlay) {
  if (!hasSceneOpaqueDraws(p)) {
    return;
  }

  const SceneOpaqueDrawPlan plan =
      buildSceneOpaqueDrawPlan({
          .gpuIndirectAvailable = p.services.gpuCullManager != nullptr &&
              p.services.gpuCullManager->frustumDrawsValid(p.runtime.imageIndex),
          .occludedGpuIndirectAvailable = p.services.gpuCullManager != nullptr &&
              p.services.gpuCullManager->occlusionDrawsValid(p.runtime.imageIndex),
          .preferOccludedGpuIndirect = true,
          .draws = sceneOpaqueDrawLists(p.draws)});
  const VkPipeline pipeline = forwardRasterPipelineHandle(p, pipelineIds[0]);
  bindForwardOpaqueLightingSets(cmd, layout, p);
  (void)recordSceneOpaqueDrawCommands(
      cmd,
      {.plan = &plan,
       .geometry = {.descriptorSet = forwardRasterDescriptorSet(
                        p, ForwardRasterDescriptorSetId::Scene),
                    .vertexSlice = p.scene.vertexSlice,
                    .indexSlice = p.scene.indexSlice,
                    .indexType = p.scene.indexType},
       .pipelines = {.primary = pipeline,
                     .frontCull = forwardRasterPipelineHandle(p, pipelineIds[1]),
                     .noCull = forwardRasterPipelineHandle(p, pipelineIds[2])},
       .pipelineLayout = layout,
       .pushConstants = bindlessPushConstants(p),
       .imageIndex = p.runtime.imageIndex,
       .debugOverlay = &debugOverlay,
       .gpuCullManager = p.services.gpuCullManager});
}

void recordSceneTransparent(VkCommandBuffer cmd, const FrameRecordParams& p,
                            VkPipelineLayout layout,
                            SceneTransparentDrawPipelineHandles pipelines,
                            const DebugOverlayRenderer& debugOverlay) {
  if (!hasSceneTransparentDraws(p)) {
    return;
  }

  const std::array<VkDescriptorSet, 4> descriptorSets =
      forwardDescriptorSets(p, ForwardRasterDescriptorSetId::Scene);
  const SceneTransparentDrawPlan plan =
      buildSceneTransparentDrawPlan(sceneTransparentDrawLists(p.draws));
  (void)recordSceneTransparentDrawCommands(
      cmd, {.plan = &plan,
            .geometry = {.descriptorSets = descriptorSets,
                         .vertexSlice = p.scene.vertexSlice,
                         .indexSlice = p.scene.indexSlice,
                         .indexType = p.scene.indexType},
            .pipelines = pipelines,
            .pipelineLayout = layout,
            .pushConstants = bindlessPushConstants(p),
            .debugOverlay = &debugOverlay});
}

void recordBimSurface(VkCommandBuffer cmd, const FrameRecordParams& p,
                      BimSurfacePassKind kind, bool passReady,
                      VkPipeline singleSided, VkPipeline windingFlipped,
                      VkPipeline doubleSided, VkPipelineLayout layout,
                      const DebugOverlayRenderer& debugOverlay) {
  if (!passReady) {
    return;
  }

  const bool transparentPass =
      kind == BimSurfacePassKind::TransparentLighting;
  const std::array<VkDescriptorSet, 2> opaqueDescriptorSets =
      forwardOpaqueDescriptorSets(p, ForwardRasterDescriptorSetId::BimScene);
  const std::array<VkDescriptorSet, 4> transparentDescriptorSets =
      forwardDescriptorSets(p, ForwardRasterDescriptorSetId::BimScene);
  const std::span<const VkDescriptorSet> descriptorSets =
      transparentPass ? std::span<const VkDescriptorSet>(transparentDescriptorSets)
                      : std::span<const VkDescriptorSet>(opaqueDescriptorSets);
  container::gpu::BindlessPushConstants basePushConstants =
      bindlessPushConstants(p);
  basePushConstants.semanticColorMode = p.bim.semanticColorMode;
  if (!transparentPass) {
    bindForwardOpaqueLightingSets(cmd, layout, p);
  }
  const BimSurfacePassPlan plan = buildBimSurfaceFramePassPlan(
      {.kind = kind,
       .passReady = true,
       .draws = bimSurfaceDrawSources(p.bim),
       .geometry = {.descriptorSets = descriptorSets,
                    .vertexSlice = p.bim.scene.vertexSlice,
                    .indexSlice = p.bim.scene.indexSlice,
                    .indexType = p.bim.scene.indexType},
       .pipelines = {.singleSided = singleSided,
                     .windingFlipped = windingFlipped,
                     .doubleSided = doubleSided},
       .pushConstants = &basePushConstants,
       .semanticColorMode = p.bim.semanticColorMode});
  (void)recordBimSurfacePassCommands(
      cmd, {.plan = &plan,
            .geometry = {.descriptorSets = descriptorSets,
                         .vertexSlice = p.bim.scene.vertexSlice,
                         .indexSlice = p.bim.scene.indexSlice,
                         .indexType = p.bim.scene.indexType},
            .singleSidedPipeline = singleSided,
            .windingFlippedPipeline = windingFlipped,
            .doubleSidedPipeline = doubleSided,
            .pipelineLayout = layout,
            .pushConstants = bimSurfaceRasterPassPushConstants(
                basePushConstants, plan),
            .debugOverlay = &debugOverlay,
            .bimManager = p.services.bimManager});
}

void recordForwardTransparent(VkCommandBuffer cmd, const FrameRecordParams& p,
                              bool multisample,
                              const DebugOverlayRenderer& debugOverlay) {
  using Pipeline = ForwardRasterPipelineId;
  const auto ids = multisample
      ? std::array{Pipeline::TransparentMsaa, Pipeline::TransparentMsaaFrontCull,
                   Pipeline::TransparentMsaaNoCull}
      : std::array{Pipeline::Transparent, Pipeline::TransparentFrontCull,
                   Pipeline::TransparentNoCull};
  const SceneTransparentDrawPipelineHandles pipelines{
      .primary = forwardRasterPipelineHandle(p, ids[0]),
      .frontCull = forwardRasterPipelineHandle(p, ids[1]),
      .noCull = forwardRasterPipelineHandle(p, ids[2])};
  const auto layout =
      forwardRasterPipelineLayout(p, ForwardRasterPipelineLayoutId::Transparent);
  recordSceneTransparent(cmd, p, layout, pipelines, debugOverlay);
  recordBimSurface(cmd, p, BimSurfacePassKind::TransparentLighting,
                   hasBimTransparentDraws(p.bim), pipelines.primary,
                   pipelines.frontCull, pipelines.noCull, layout, debugOverlay);
}

void recordForwardOpaqueAndSky(VkCommandBuffer cmd, const FrameRecordParams& p,
                               const DebugOverlayRenderer& debugOverlay,
                               bool reflectionInputs = false) {
  const auto opaqueLayout = forwardOpaquePipelineLayout(p);
  const auto opaquePipelineIds = forwardOpaquePipelineIds(p, reflectionInputs);
  recordSceneOpaque(cmd, p, opaqueLayout, opaquePipelineIds, debugOverlay);
  recordBimSurface(cmd, p, BimSurfacePassKind::OpaqueLighting,
                   hasBimOpaqueDraws(p.bim),
                   forwardRasterPipelineHandle(p, opaquePipelineIds[0]),
                   forwardRasterPipelineHandle(p, opaquePipelineIds[1]),
                   forwardRasterPipelineHandle(p, opaquePipelineIds[2]),
                   opaqueLayout, debugOverlay);

  // Both camera descriptor sets carry the same camera, including empty scenes.
  const auto sky = forwardRasterPipelineHandle(p, reflectionInputs
      ? ForwardRasterPipelineId::SkySsr : ForwardRasterPipelineId::Sky);
  if (!hasForwardRasterSkyInputs(p) || sky == VK_NULL_HANDLE)
    return;
  const auto cameraSet = forwardRasterDescriptorSetReady(p, ForwardRasterDescriptorSetId::Scene)
      ? forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::Scene)
      : forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::BimScene);
  const auto lightSet = forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::Light);
  const auto environmentSet = forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::FrameLighting);
  const auto layout = forwardRasterPipelineLayout(p, ForwardRasterPipelineLayoutId::Transparent);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, sky);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          layout, 0, 1, &cameraSet, 0, nullptr);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          layout, 1, 1, &lightSet, 0, nullptr);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                          layout, 3, 1, &environmentSet, 0, nullptr);
  vkCmdDraw(cmd, 3, 1, 0, 0);
}

void recordForwardMultisampleTransparency(
    VkCommandBuffer cmd, const FrameRecordParams& p, VkExtent2D extent,
    const DebugOverlayRenderer& debugOverlay, bool sortOpaqueTint) {
  const auto oitSet = forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::Oit);
  recordForwardTransparent(cmd, p, true, debugOverlay);
  recordMultisampleBimOverlays(cmd, p, oitSet, debugOverlay);
  if (hasMultisampleRasterWireframeOverlayDraws(p) || hasMultisampleRasterEditorDiagnosticDraws(p))
    recordForwardBimOverlays(cmd, p, debugOverlay, extent, oitSet, true, sortOpaqueTint);
}

bool recordForwardResolvedTransparency(
    VkCommandBuffer cmd, const FrameRecordParams& p,
    const DebugOverlayRenderer& debugOverlay, bool recordOit, bool multisample,
    bool drawOverlays = true) {
  const auto* target = forwardRasterFramebufferBinding(p, ForwardRasterFramebufferId::TransparentLighting);
  const auto clearValues = lightingClearValues();
  if (!target || !recordRenderPassBeginCommands(
          cmd, {.renderPass = target->renderPass,
                .framebuffer = target->framebuffer, .renderArea = {{0, 0}, target->extent},
                .clearValues = clearValues})) {
    return false;
  }
  recordSceneViewportAndScissor(cmd, target->extent);
  const bool singleSampleOit = recordOit && !multisample;
  if (singleSampleOit)
    recordForwardTransparent(cmd, p, false, debugOverlay);
  if (!multisample && drawOverlays) {
    recordForwardBimOverlays(cmd, p, debugOverlay, target->extent,
        singleSampleOit ? forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::Oit) : VK_NULL_HANDLE);
  }
  return recordRenderPassEndCommands(cmd);
}

}  // namespace

bool hasForwardRasterSkyInputs(const FrameRecordParams &p) {
  return hasForwardLightSets(p) &&
         (forwardRasterDescriptorSetReady(
              p, ForwardRasterDescriptorSetId::Scene) ||
          forwardRasterDescriptorSetReady(
              p, ForwardRasterDescriptorSetId::BimScene));
}

bool hasForwardRasterNativePrimitiveDraws(const FrameRecordParams &p) {
  return hasNativePoints(p) || hasNativeCurves(p) || hasNativeCurveStrokes(p);
}

RenderPassReadiness
checkForwardRasterLightingPassReadiness(const FrameRecordParams& p) {
  const bool hasGeometry = hasAnyDraws(p);
  const bool splatOnly = !hasGeometry && (p.gaussianSplats.hasDraws() || p.radianceFields.hasDraws());
  if (!hasGeometry && !splatOnly && !hasForwardRasterSkyInputs(p)) {
    return notNeeded();
  }

  const bool oitAllowed = rasterFrameAllowsOit(p);
  const bool sceneOpaqueDraws = hasSceneOpaqueDraws(p);
  const bool sceneTransparentDraws = oitAllowed && hasSceneTransparentDraws(p);
  const bool bimOpaqueDraws = hasBimOpaqueDraws(p.bim);
  const bool bimTransparentDraws = oitAllowed && hasBimTransparentDraws(p.bim);
  const bool sceneSelection = !p.screenshot.sceneLinear && hasDrawCommands(p.draws.selectedDrawCommands);
  const bool bimSelection = !p.screenshot.sceneLinear && hasDrawCommands(p.bim.draws.selectedDrawCommands);
  if (sceneSelection || bimSelection) {
    if (p.pushConstants.wireframe == nullptr ||
        !forwardRasterPipelineLayoutReady(
            p, ForwardRasterPipelineLayoutId::Wireframe) ||
        !forwardRasterPipelineReady(p, ForwardRasterPipelineId::SelectionMask) ||
        !forwardRasterPipelineReady(p, ForwardRasterPipelineId::SelectionOutline)) {
      return missing(RenderResourceId::SceneColor);
    }
    if (sceneSelection && !hasSceneGeometry(p))
      return missing(RenderResourceId::SceneGeometry);
    if (bimSelection && !hasBimGeometry(p))
      return missing(RenderResourceId::BimGeometry);
  }
  if (hasForwardRasterNativePrimitiveDraws(p)) {
    if (p.pushConstants.wireframe == nullptr || !hasBimGeometry(p))
      return missing(RenderResourceId::BimGeometry);
    if (!forwardRasterPipelineLayoutReady(
            p, ForwardRasterPipelineLayoutId::Wireframe) ||
        (hasNativePoints(p) &&
         !forwardRasterPipelineReady(
             p, p.bim.primitivePasses.pointCloud.depthTest
                    ? ForwardRasterPipelineId::BimPointCloudDepth
                    : ForwardRasterPipelineId::BimPointCloudNoDepth)) ||
        (hasNativeCurves(p) &&
         !forwardRasterPipelineReady(
             p, p.bim.primitivePasses.curves.depthTest
                    ? ForwardRasterPipelineId::BimCurveDepth
                    : ForwardRasterPipelineId::BimCurveNoDepth)) ||
        (hasNativeCurveStrokes(p) &&
         !forwardRasterPipelineReady(
             p, p.bim.primitivePasses.curves.depthTest
                    ? ForwardRasterPipelineId::BimCurveStrokeDepth
                    : ForwardRasterPipelineId::BimCurveStrokeNoDepth)))
      return missing(RenderResourceId::SceneColor);
  }
  if (!hasLightingFramebuffer(p, ForwardRasterFramebufferId::Lighting) ||
      !hasLightingFramebuffer(p,
                              ForwardRasterFramebufferId::TransparentLighting) ||
      !forwardRasterPipelineLayoutReady(
          p, ForwardRasterPipelineLayoutId::Transparent)) {
    return missing(RenderResourceId::SceneColor);
  }

  if ((sceneOpaqueDraws || bimOpaqueDraws) && !hasForwardOpaquePipeline(p)) {
    return missing(RenderResourceId::SceneColor);
  }
  if ((sceneOpaqueDraws || bimOpaqueDraws) && usesForwardRayQueries(p) &&
      p.services.rayShadowManager->traceDescriptorSet(p.runtime.imageIndex) ==
          VK_NULL_HANDLE) {
    return missing(RenderResourceId::RayScene);
  }
  if ((sceneOpaqueDraws || sceneTransparentDraws) && !hasSceneGeometry(p)) {
    return missing(RenderResourceId::SceneGeometry);
  }
  if ((bimOpaqueDraws || bimTransparentDraws) && !hasBimGeometry(p)) {
    return missing(RenderResourceId::BimGeometry);
  }
  if ((sceneOpaqueDraws || bimOpaqueDraws) && !hasForwardLightSets(p)) {
    return missing(RenderResourceId::SceneGeometry);
  }
  if ((sceneOpaqueDraws || bimOpaqueDraws) &&
      (p.services.ddgiManager == nullptr ||
       p.services.ddgiManager->descriptorLayout() != VK_NULL_HANDLE) &&
      p.services.ddgiReadDescriptorSet == VK_NULL_HANDLE) {
    return missing(RenderResourceId::SceneColor);
  }
  if ((sceneTransparentDraws || bimTransparentDraws) &&
      (!hasForwardTransparentSets(p) || !hasForwardTransparentPipelines(p))) {
    return missing(RenderResourceId::SceneColor);
  }

  if (!splatOnly && !hasForwardRasterSkyInputs(p))
    return missing(RenderResourceId::CameraBuffer);
  if (!splatOnly && !forwardRasterPipelineReady(p, ForwardRasterPipelineId::Sky))
    return missing(RenderResourceId::SceneColor);
  return ready();
}

bool hasForwardRasterReflectionLightingInputs(const FrameRecordParams& p) {
  if (!hasLightingFramebuffer(p, ForwardRasterFramebufferId::Lighting) ||
      !forwardRasterPipelineReady(p, ForwardRasterPipelineId::SkySsr)) {
    return false;
  }
  return std::ranges::all_of(forwardOpaquePipelineIds(p, true), [&p](auto id) {
    return forwardRasterPipelineReady(p, id);
  });
}

bool recordForwardRasterReflectionLightingPassCommands(
    VkCommandBuffer cmd, const FrameRecordParams& p) {
  auto* reflections = p.services.screenReflectionPass;
  const auto* target = forwardRasterFramebufferBinding(p, ForwardRasterFramebufferId::Lighting);
  if (!target || !reflections || !hasForwardRasterReflectionLightingInputs(p))
    return false;

  const auto inputViews = reflections->forwardInputViews(p.runtime.imageIndex);
  if (!std::ranges::all_of(inputViews, [](VkImageView view) { return view != VK_NULL_HANDLE; }))
    return false;

  auto pass = *target->renderPass;
  auto attachments = *target->framebuffer;
  std::vector<VkClearValue> clearValues(pass.attachments.size() + inputViews.size());
  std::ranges::copy(lightingClearValues(), clearValues.begin());
  clearValues[pass.attachments.size() + 1u].color.float32[3] = 1.0f;
  for (size_t i = 0; i < inputViews.size(); ++i) {
    const auto format = kForwardScreenReflectionInputFormats[i];
    pass.colors.push_back({static_cast<uint32_t>(pass.attachments.size()),
                           VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
    pass.colorFormats.push_back(format);
    pass.attachments.push_back({.format = format, .samples = pass.samples,
        .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE,
        .stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE,
        .stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE,
        .initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
        .finalLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL});
    attachments.attachments.push_back(inputViews[i]);
  }
  reflections->prepareForwardInputs(cmd, p.runtime.imageIndex);
  if (!recordRenderPassBeginCommands(
          cmd, {.renderPass = &pass, .framebuffer = &attachments,
                .renderArea = {{0, 0}, target->extent}, .clearValues = clearValues})) {
    return false;
  }
  recordSceneViewportAndScissor(cmd, target->extent);
  recordForwardOpaqueAndSky(cmd, p, DebugOverlayRenderer{}, true);
  return recordRenderPassEndCommands(cmd);
}

bool recordForwardRasterPostReflectionLightingPassCommands(
    VkCommandBuffer cmd, const FrameRecordParams& p, bool oitActive) {
  const DebugOverlayRenderer debugOverlay{};
  // The raw diagnostic keeps the reflection payload intact but still needs
  // the resolved depth layout used by the post-process descriptor.
  if (capturesRawScreenReflectionDiagnostic(p))
    return recordForwardResolvedTransparency(cmd, p, debugOverlay, false, false, false);

  const bool recordOit = oitActive && rasterFrameAllowsOit(p);
  const bool multisample = usesMultisampleOit(p);
  if (recordOit && multisample) {
    const auto* target = forwardRasterFramebufferBinding(p, ForwardRasterFramebufferId::Lighting);
    if (!target)
      return false;

    // The reflected HDR and its resolved scene color already exist. Gather
    // covered fragments using the original MSAA depth without resolving over
    // either output. All display color, including normal tint, enters OIT.
    auto pass = *target->renderPass;
    pass.resolves.clear();
    pass.attachments.resize(2);
    auto& color = pass.attachments[0];
    color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color.initialLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    auto& depth = pass.attachments[pass.depth.attachment];
    depth.initialLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    depth.storeOp = VK_ATTACHMENT_STORE_OP_NONE;
    depth.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_NONE;
    depth.stencilStoreOp = VK_ATTACHMENT_STORE_OP_NONE;
    pass.depth.layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL;
    if (!recordRenderPassBeginCommands(
            cmd, {.renderPass = &pass, .framebuffer = target->framebuffer,
                  .renderArea = {{0, 0}, target->extent}})) {
      return false;
    }
    recordSceneViewportAndScissor(cmd, target->extent);
    recordForwardMultisampleTransparency(cmd, p, target->extent, debugOverlay, true);
    if (!recordRenderPassEndCommands(cmd))
      return false;
  }
  return recordForwardResolvedTransparency(cmd, p, debugOverlay, recordOit, multisample);
}

bool recordForwardRasterLightingPassCommands(VkCommandBuffer commandBuffer,
                                             const FrameRecordParams& p,
                                             bool oitActive,
                                             bool deferTransparency) {
  if (commandBuffer == VK_NULL_HANDLE ||
      !checkForwardRasterLightingPassReadiness(p).ready) {
    return false;
  }

  const FrameFramebufferBinding* framebuffer =
      forwardRasterFramebufferBinding(p, ForwardRasterFramebufferId::Lighting);
  if (framebuffer == nullptr) {
    return false;
  }

  const std::array<VkClearValue, 2> clearValues = lightingClearValues();
  if (!recordRenderPassBeginCommands(
          commandBuffer,
          {.renderPass = framebuffer->renderPass,
           .framebuffer = framebuffer->framebuffer,
           .renderArea = {.offset = {0, 0}, .extent = framebuffer->extent},
           .clearValues = clearValues})) {
    return false;
  }

  recordSceneViewportAndScissor(commandBuffer, framebuffer->extent);
  const DebugOverlayRenderer debugOverlay{};
  const bool recordOit = oitActive && rasterFrameAllowsOit(p);
  const bool multisample = usesMultisampleOit(p);
  const bool fullWireframe = p.debug.fullWireframe();
  if (!fullWireframe)
    recordForwardOpaqueAndSky(commandBuffer, p, debugOverlay);
  if (deferTransparency)
    return recordRenderPassEndCommands(commandBuffer);
  if (recordOit && multisample)
    recordForwardMultisampleTransparency(commandBuffer, p, framebuffer->extent, debugOverlay, false);
  (void)recordRenderPassEndCommands(commandBuffer);

  // This scope prepares resolved depth for post-processing and handles
  // overlays and transparency on the single-sample route.
  return recordForwardResolvedTransparency(commandBuffer, p, debugOverlay, recordOit, multisample);
}

}  // namespace container::renderer
