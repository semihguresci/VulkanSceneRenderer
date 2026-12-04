#include "Container/renderer/bim/BimLightingOverlayRecorder.h"

#include "Container/renderer/bim/BimFloorPlanDisplay.h"
#include "Container/renderer/bim/BimPrimitivePassRecorder.h"
#include "Container/renderer/bim/BimSectionClipCapPassRecorder.h"
#include "Container/renderer/core/FrameRecorder.h"
#include "Container/renderer/deferred/DeferredRasterDebugOverlayRecorder.h"
#include "Container/renderer/deferred/DeferredRasterLighting.h"
#include "Container/renderer/effects/OitManager.h"
#include "Container/renderer/forward/ForwardRasterPipelineBridge.h"
#include "Container/renderer/forward/ForwardRasterResourceBridge.h"
#include "Container/renderer/scene/SceneViewport.h"

#include <glm/gtc/color_space.hpp>

#include <algorithm>
#include <array>

namespace container::renderer {

namespace {

[[nodiscard]] bool hasDrawCommands(const std::vector<DrawCommand> *commands) {
  return commands != nullptr && !commands->empty();
}

[[nodiscard]] bool bindBimPresentationDepth(VkCommandBuffer cmd, const FrameRecordParams &p,
                                            VkExtent2D extent, VkPipelineLayout layout,
                                            WireframePushConstants &pushConstants) {
  const auto frameLighting = forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::FrameLighting);
  const auto *depth = forwardRasterImageBinding(p, ForwardRasterImageId::DepthSamplingView);
  if (frameLighting == VK_NULL_HANDLE || depth == nullptr || depth->view == VK_NULL_HANDLE ||
      depth->extent.width != extent.width || depth->extent.height != extent.height)
    return false;

  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &frameLighting, 0, nullptr);
  if (depth->format == VK_FORMAT_D24_UNORM_S8_UINT)
    pushConstants.floorPlanDepthTolerance = 2.0f / 16777215.0f;
  return true;
}

[[nodiscard]] bool canSortRasterDisplayOverlays(const FrameRecordParams &p,
                                                VkDescriptorSet oitSet) {
  const auto mode = static_cast<ui::GBufferViewMode>(p.debug.displayMode);
  return oitSet != VK_NULL_HANDLE && !p.screenshot.sceneLinear &&
         (mode == ui::GBufferViewMode::Lit || mode == ui::GBufferViewMode::Overview);
}

[[nodiscard]] bool bimMultisampleGatherReady(const FrameRecordParams &p, VkDescriptorSet oitSet) {
  const auto technique = p.runtime.activeTechnique;
  return p.pushConstants.wireframe && !p.debug.fullWireframe() && oitSet != VK_NULL_HANDLE &&
         (technique == RenderTechniqueId::ForwardRaster || technique == RenderTechniqueId::DeferredRaster) &&
         p.pipelineLayout(RenderTechniqueId::ForwardRaster, kBimNativeOitLayout) != VK_NULL_HANDLE;
}

[[nodiscard]] std::array<VkPipeline, 2>
rasterWireframeOitPipelines(const FrameRecordParams &p, bool depthTest, bool multisample) {
  if (multisample) {
    const auto technique = p.runtime.activeTechnique;
    return {p.pipelineHandle(technique, depthTest ? kBimDepthWireframeOitMsaaPipeline
                                                 : kBimNoDepthWireframeOitMsaaPipeline),
            p.pipelineHandle(technique, depthTest ? kBimDepthWireframeOitMsaaFrontCullPipeline
                                                 : kBimNoDepthWireframeOitMsaaFrontCullPipeline)};
  }

  return {p.pipelineHandle(RenderTechniqueId::ForwardRaster,
                           depthTest ? kBimDepthWireframeOitPipeline : kBimNoDepthWireframeOitPipeline),
          p.pipelineHandle(RenderTechniqueId::ForwardRaster,
                           depthTest ? kBimDepthWireframeOitFrontCullPipeline : kBimNoDepthWireframeOitFrontCullPipeline)};
}

[[nodiscard]] bool hasWireframeTriangleDraws(const FrameDrawLists &draws) {
  return hasDrawCommands(draws.opaqueSingleSidedDrawCommands) ||
         hasDrawCommands(draws.opaqueWindingFlippedDrawCommands) ||
         hasDrawCommands(draws.opaqueDoubleSidedDrawCommands) ||
         hasDrawCommands(draws.transparentSingleSidedDrawCommands) ||
         hasDrawCommands(draws.transparentWindingFlippedDrawCommands) ||
         hasDrawCommands(draws.transparentDoubleSidedDrawCommands);
}

template <typename HasDraws>
[[nodiscard]] bool hasRasterOverlayDraws(const FrameRecordParams &p, HasDraws hasDraws) {
  const auto technique = p.runtime.activeTechnique;
  const auto geometryReady = [&](const char *set, const FrameSceneGeometry &geometry) {
    return p.descriptorSet(technique, set) && geometry.vertexSlice.buffer && geometry.indexSlice.buffer &&
           (technique != RenderTechniqueId::ForwardRaster || p.pushConstants.bindless);
  };
  return (geometryReady("scene-descriptor-set", p.scene) && hasDraws(p.draws)) ||
         (geometryReady("bim-scene-descriptor-set", p.bim.scene) &&
          (hasDraws(p.bim.draws) || hasDraws(p.bim.pointDraws) || hasDraws(p.bim.curveDraws)));
}

[[nodiscard]] bool drawsNormalValidationFill(const container::gpu::NormalValidationSettings &settings) {
  return settings.showFaceFill && settings.faceAlpha > 0.001f;
}

[[nodiscard]] bool presentsBimXrayClash(const FrameRecordParams &p) {
  const auto technique = p.runtime.activeTechnique;
  const auto mode = static_cast<ui::GBufferViewMode>(p.debug.displayMode);
  const auto &markers = p.bim.coordinationMarkers;
  return (technique == RenderTechniqueId::ForwardRaster || technique == RenderTechniqueId::DeferredRaster) &&
         (mode == ui::GBufferViewMode::Lit || mode == ui::GBufferViewMode::Overview) &&
         !p.screenshot.sceneLinear && markers.clashMarkersEnabled && !markers.clashDepthTest &&
         hasDrawCommands(p.bim.coordinationClashMarkerDrawCommands);
}

[[nodiscard]] bool referenceLitPresentationView(const FrameRecordParams &p) {
  return isReferenceRayTechnique(p.runtime.activeTechnique) && !p.screenshot.sceneLinear &&
         p.debug.displayMode == static_cast<uint32_t>(ui::GBufferViewMode::Lit);
}

[[nodiscard]] WireframePushConstants referenceWireframeConstants(const FrameRecordParams &p) {
  WireframePushConstants pushConstants = *p.pushConstants.wireframe;
  pushConstants.viewFlags = kWireframeUnjitteredCamera;
  pushConstants.useObjectColor = 0u;
  if (p.pushConstants.bindless) {
    pushConstants.sectionPlaneEnabled = p.pushConstants.bindless->sectionPlaneEnabled;
    pushConstants.sectionPlane = p.pushConstants.bindless->sectionPlane;
  }
  return pushConstants;
}

[[nodiscard]] bool meshSelectionPresentationView(const FrameRecordParams &p) {
  const auto technique = p.runtime.activeTechnique;
  const auto mode = static_cast<ui::GBufferViewMode>(p.debug.displayMode);
  return referenceLitPresentationView(p) ||
         ((technique == RenderTechniqueId::ForwardRaster || technique == RenderTechniqueId::DeferredRaster) &&
          (mode == ui::GBufferViewMode::Lit || mode == ui::GBufferViewMode::Overview) &&
          !p.screenshot.sceneLinear);
}

[[nodiscard]] RenderTechniqueId meshSelectionResourceTechnique(const FrameRecordParams &p) {
  const auto technique = p.runtime.activeTechnique;
  // Both reference engines run the Forward presentation pass.
  return isReferenceRayTechnique(technique) ? RenderTechniqueId::ForwardRaster : technique;
}

[[nodiscard]] bool meshSelectionPresentationReady(const FrameRecordParams &p) {
  if (!meshSelectionPresentationView(p) || !p.pushConstants.wireframe || !p.postProcess.renderPass)
    return false;

  const auto *graph = p.services.renderGraph;
  const auto *postProcess = graph ? graph->findPass(RenderPassId::PostProcess) : nullptr;
  const auto *targets = p.swapchain.swapChainFramebuffers;
  if (!postProcess || !postProcess->enabled || !targets || p.runtime.imageIndex >= targets->size())
    return false;

  constexpr auto forward = RenderTechniqueId::ForwardRaster;
  const auto technique = meshSelectionResourceTechnique(p);
  const auto *target = (*targets)[p.runtime.imageIndex];
  const auto *mask = p.imageBinding(forward, kBimSelectionStrokeImage);
  return target && target->width > 0u && target->height > 0u &&
         mask && mask->image && mask->view &&
         mask->extent.width == target->width && mask->extent.height == target->height &&
         p.pipelineLayout(technique, "wireframe") && p.pipelineLayout(technique, "post-process") &&
         p.pipelineHandle(technique, "post-process") && p.descriptorSet(technique, "post-process-descriptor-set") &&
         p.descriptorSet(technique, "oit-descriptor-set") &&
         p.pipelineHandle(forward, kBimSelectionClearSilhouettePipeline) &&
         p.pipelineHandle(forward, kBimSelectionExpandSilhouettePipeline) &&
         p.pipelineHandle(forward, kBimSelectionDisplayPipeline);
}

[[nodiscard]] bool hasSelectedMeshGeometry(const FrameRecordParams &p, bool bim) {
  const auto &geometry = bim ? p.bim.scene : p.scene;
  const auto &draws = bim ? p.bim.draws : p.draws;
  return hasDrawCommands(draws.selectedDrawCommands) && geometry.vertexSlice.buffer && geometry.indexSlice.buffer &&
         p.descriptorSet(meshSelectionResourceTechnique(p), bim ? "bim-scene-descriptor-set" : "scene-descriptor-set");
}

[[nodiscard]] bool presentsBimMeshSelection(const FrameRecordParams &p) {
  return hasSelectedMeshGeometry(p, true) && meshSelectionPresentationReady(p);
}

BimLightingOverlayGeometryBinding overlayGeometry(
    VkDescriptorSet descriptorSet, const FrameSceneGeometry &scene) {
  return {.descriptorSet = descriptorSet,
          .vertexSlice = scene.vertexSlice,
          .indexSlice = scene.indexSlice,
          .indexType = scene.indexType};
}

[[nodiscard]] bool recordDepthSortedOverlay(
    VkCommandBuffer cmd, BimPrimitivePassRecordInputs inputs,
    const BimLightingOverlayFrameStyleState &style,
    const std::vector<DrawCommand> *commands) {
  const BimPrimitivePassPlan plan{
      .active = true,
      .depthTest = true,
      .opacity = sanitizeBimLightingOverlayOpacity(style.opacity),
      .primitiveSize = sanitizeBimLightingOverlayLineWidth(style.lineWidth),
      .cpuDrawSources = {commands}};
  inputs.plan = &plan;
  inputs.geometryReady = true;
  inputs.color = style.color;
  return recordBimPrimitivePassCommands(cmd, inputs);
}

BimPrimitivePassDrawLists primitiveDrawLists(const FrameDrawLists &draws) {
  return {.opaqueDrawCommands = draws.opaqueDrawCommands,
          .opaqueSingleSidedDrawCommands = draws.opaqueSingleSidedDrawCommands,
          .opaqueWindingFlippedDrawCommands = draws.opaqueWindingFlippedDrawCommands,
          .opaqueDoubleSidedDrawCommands = draws.opaqueDoubleSidedDrawCommands,
          .transparentDrawCommands = draws.transparentDrawCommands,
          .transparentSingleSidedDrawCommands = draws.transparentSingleSidedDrawCommands,
          .transparentWindingFlippedDrawCommands = draws.transparentWindingFlippedDrawCommands,
          .transparentDoubleSidedDrawCommands = draws.transparentDoubleSidedDrawCommands};
}

[[nodiscard]] bool hasDepthTestedNativePrimitive(
    bool enabled, bool depthTest, const BimPrimitivePassDrawLists &draws) {
  return enabled && depthTest && hasBimPrimitivePassDrawCommands(draws);
}

BimLightingOverlayDrawLists overlayDrawLists(const FrameDrawLists &draws) {
  return {.opaqueSingleSidedDrawCommands = draws.opaqueSingleSidedDrawCommands,
          .transparentSingleSidedDrawCommands = draws.transparentSingleSidedDrawCommands,
          .opaqueWindingFlippedDrawCommands = draws.opaqueWindingFlippedDrawCommands,
          .transparentWindingFlippedDrawCommands = draws.transparentWindingFlippedDrawCommands,
          .opaqueDoubleSidedDrawCommands = draws.opaqueDoubleSidedDrawCommands,
          .transparentDoubleSidedDrawCommands = draws.transparentDoubleSidedDrawCommands};
}

BimSectionClipCapFramePassStyle sectionClipCapStyle(
    const FrameBimResources &bim, bool wideLinesSupported) {
  const auto &style = bim.sectionClipCaps;
  const auto &elevation = bim.technicalElevation;
  const auto &geometry = bim.sectionClipCapGeometry;
  const bool technicalCaps = elevation.enabled && elevation.sectionCapsEnabled;
  return {.enabled = style.enabled || technicalCaps,
          .fillEnabled = technicalCaps ? elevation.capFillEnabled : style.fillEnabled,
          .hatchEnabled = technicalCaps ? elevation.capHatchingEnabled : style.hatchEnabled,
          .wideLinesSupported = wideLinesSupported,
          .fillColor = style.fillColor,
          .hatchColor = style.hatchColor,
          .hatchLineWidth = technicalCaps
                                ? std::max(style.hatchLineWidth, elevation.lineWidth)
                                : style.hatchLineWidth,
          .fillDrawCommands = geometry.fillDrawCommands,
          .hatchDrawCommands = geometry.hatchDrawCommands,
          .fillDrawStyles = geometry.fillDrawStyles,
          .hatchDrawStyles = geometry.hatchDrawStyles,
          .sectionMarkerLines = geometry.sectionMarkerLines};
}

[[nodiscard]] bool
hasRequiredInputs(const BimLightingOverlayRecordInputs &inputs) {
  return inputs.plan != nullptr && inputs.wireframeLayout != VK_NULL_HANDLE &&
         inputs.wireframePushConstants != nullptr &&
         inputs.debugOverlay != nullptr;
}

[[nodiscard]] VkPipeline choosePipeline(VkPipeline preferred,
                                        VkPipeline fallback) {
  return preferred != VK_NULL_HANDLE ? preferred : fallback;
}

[[nodiscard]] uint32_t nonzeroExtent(uint32_t value) {
  return value == 0u ? 1u : value;
}

[[nodiscard]] BimLightingOverlayPipelineReadiness
bimLightingOverlayPipelineReadiness(
    const BimLightingOverlayPipelineHandles &pipelines) {
  return {.wireframeDepth = pipelines.wireframeDepth != VK_NULL_HANDLE,
          .wireframeNoDepth = pipelines.wireframeNoDepth != VK_NULL_HANDLE,
          .bimFloorPlanDepth = pipelines.bimFloorPlanDepth != VK_NULL_HANDLE,
          .bimFloorPlanNoDepth =
              pipelines.bimFloorPlanNoDepth != VK_NULL_HANDLE,
          .bimPointCloudDepth = pipelines.bimPointCloudDepth != VK_NULL_HANDLE,
          .bimCurveDepth = pipelines.bimCurveDepth != VK_NULL_HANDLE,
          .bimCurveStrokeDepth = pipelines.bimCurveStrokeDepth != VK_NULL_HANDLE,
          .selectionMask = pipelines.selectionMask != VK_NULL_HANDLE,
          .selectionOutline = pipelines.selectionOutline != VK_NULL_HANDLE};
}

[[nodiscard]] BimLightingOverlayStyleInputs
bimLightingOverlayStyleInputs(const BimLightingOverlayFrameStyleState &style,
                              BimLightingOverlayDrawLists draws) {
  return {.enabled = style.enabled,
          .depthTest = style.depthTest,
          .color = style.color,
          .opacity = style.opacity,
          .lineWidth = style.lineWidth,
          .draws = draws};
}

[[nodiscard]] BimLightingFloorPlanOverlayInputs
bimLightingFloorPlanOverlayInputs(
    const BimLightingOverlayFrameStyleState &style,
    const std::vector<DrawCommand> *commands) {
  return {.enabled = style.enabled,
          .depthTest = style.depthTest,
          .color = style.color,
          .opacity = style.opacity,
          .lineWidth = style.lineWidth,
          .commands = commands};
}

[[nodiscard]] VkPipeline pipelineForBimLightingOverlay(
    BimLightingOverlayPipeline pipeline,
    const BimLightingOverlayPipelineHandles &pipelines) {
  switch (pipeline) {
  case BimLightingOverlayPipeline::WireframeDepth:
    return pipelines.wireframeDepth;
  case BimLightingOverlayPipeline::WireframeNoDepth:
    return pipelines.wireframeNoDepth;
  case BimLightingOverlayPipeline::WireframeDepthFrontCull:
    return choosePipeline(pipelines.wireframeDepthFrontCull,
                          pipelines.wireframeDepth);
  case BimLightingOverlayPipeline::WireframeNoDepthFrontCull:
    return choosePipeline(pipelines.wireframeNoDepthFrontCull,
                          pipelines.wireframeNoDepth);
  case BimLightingOverlayPipeline::BimFloorPlanDepth:
    return pipelines.bimFloorPlanDepth;
  case BimLightingOverlayPipeline::BimFloorPlanNoDepth:
    return pipelines.bimFloorPlanNoDepth;
  case BimLightingOverlayPipeline::BimPointCloudDepth:
    return pipelines.bimPointCloudDepth;
  case BimLightingOverlayPipeline::BimCurveDepth:
    return pipelines.bimCurveDepth;
  case BimLightingOverlayPipeline::BimCurveStrokeDepth:
    return pipelines.bimCurveStrokeDepth;
  }
  return VK_NULL_HANDLE;
}

void bindGeometry(VkCommandBuffer cmd,
                  const BimLightingOverlayGeometryBinding &geometry,
                  VkPipelineLayout layout) {
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1,
                          &geometry.descriptorSet, 0, nullptr);
  const VkDeviceSize offsets[] = {geometry.vertexSlice.offset};
  vkCmdBindVertexBuffers(cmd, 0, 1, &geometry.vertexSlice.buffer, offsets);
  vkCmdBindIndexBuffer(cmd, geometry.indexSlice.buffer,
                       geometry.indexSlice.offset, geometry.indexType);
}

[[nodiscard]] bool
bindGeometryIfReady(VkCommandBuffer cmd,
                    const BimLightingOverlayGeometryBinding &geometry,
                    VkPipelineLayout layout) {
  if (geometry.descriptorSet == VK_NULL_HANDLE ||
      geometry.vertexSlice.buffer == VK_NULL_HANDLE ||
      geometry.indexSlice.buffer == VK_NULL_HANDLE) {
    return false;
  }
  bindGeometry(cmd, geometry, layout);
  return true;
}

void bindWireframePipeline(VkCommandBuffer cmd, VkPipeline pipeline,
                           float lineWidth,
                           const BimLightingOverlayRecordInputs &inputs) {
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
  if (inputs.wireframeRasterModeSupported) {
    vkCmdSetLineWidth(cmd,
                      inputs.wireframeWideLinesSupported ? lineWidth : 1.0f);
  }
}

bool drawStyleOverlayRoutes(VkCommandBuffer cmd,
                            const BimLightingOverlayStylePlan &plan,
                            const BimLightingOverlayRecordInputs &inputs,
                            WireframePushConstants &pushConstants) {
  if (!plan.active) {
    return false;
  }

  bool recorded = false;
  for (uint32_t routeIndex = 0u; routeIndex < plan.routeCount; ++routeIndex) {
    const BimLightingOverlayDrawRoute &route = plan.routes[routeIndex];
    const VkPipeline pipeline =
        pipelineForBimLightingOverlay(route.pipeline, inputs.pipelines);
    if (!hasDrawCommands(route.commands) || pipeline == VK_NULL_HANDLE) {
      continue;
    }
    bindWireframePipeline(cmd, pipeline, route.rasterLineWidth, inputs);
    inputs.debugOverlay->drawWireframe(
        cmd, inputs.wireframeLayout, *route.commands, plan.color, plan.opacity,
        plan.drawLineWidth, pushConstants);
    recorded = true;
  }
  return recorded;
}

bool drawOverlayPlan(VkCommandBuffer cmd,
                     const BimLightingOverlayGeometryBinding &geometry,
                     const BimLightingOverlayDrawPlan &plan,
                     bool useWireframePipelineBinding,
                     const BimLightingOverlayRecordInputs &inputs,
                     WireframePushConstants &pushConstants) {
  if (!plan.active || !hasDrawCommands(plan.commands)) {
    return false;
  }
  const VkPipeline pipeline =
      pipelineForBimLightingOverlay(plan.pipeline, inputs.pipelines);
  if (pipeline == VK_NULL_HANDLE ||
      !bindGeometryIfReady(cmd, geometry, inputs.wireframeLayout)) {
    return false;
  }

  if (useWireframePipelineBinding) {
    bindWireframePipeline(cmd, pipeline, plan.rasterLineWidth, inputs);
  } else {
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
    if (plan.rasterLineWidthApplies) {
      const float lineWidth = inputs.lineListWideLinesSupported
                                  ? plan.drawLineWidth
                                  : 1.0f;
      vkCmdSetLineWidth(cmd, lineWidth);
    }
  }
  WireframePushConstants drawPushConstants = pushConstants;
  if (plan.kind == BimLightingOverlayKind::SectionPlaneVisual) {
    drawPushConstants.sectionPlaneEnabled = 0u;
  }
  inputs.debugOverlay->drawWireframe(cmd, inputs.wireframeLayout,
                                     *plan.commands, plan.color, plan.opacity,
                                     plan.drawLineWidth, drawPushConstants);
  return true;
}

bool drawSelectionOutline(VkCommandBuffer cmd,
                          const BimLightingOverlayGeometryBinding &geometry,
                          const BimLightingSelectionOutlinePlan &plan,
                          const BimLightingOverlayRecordInputs &inputs) {
  if (!plan.active || !hasDrawCommands(plan.commands) ||
      inputs.pipelines.selectionMask == VK_NULL_HANDLE ||
      inputs.pipelines.selectionOutline == VK_NULL_HANDLE ||
      !bindGeometryIfReady(cmd, geometry, inputs.wireframeLayout)) {
    return false;
  }

  WireframePushConstants pushConstants = *inputs.wireframePushConstants;
  pushConstants.padding7 = static_cast<float>(plan.framebufferWidth);
  pushConstants.padding8 = static_cast<float>(plan.framebufferHeight);

  vkCmdClearAttachments(cmd, 1, &inputs.selectionStencilClearAttachment, 1,
                        &inputs.selectionStencilClearRect);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                    inputs.pipelines.selectionMask);
  inputs.debugOverlay->drawWireframe(cmd, inputs.wireframeLayout,
                                     *plan.commands, plan.color, 1.0f,
                                     plan.maskLineWidth, pushConstants);

  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                    inputs.pipelines.selectionOutline);
  // Fill the complete pixel disk, including offsets inside its boundary, so
  // thin features and corners join into one continuous opaque stroke.
  inputs.debugOverlay->drawSelectionStroke(cmd, inputs.wireframeLayout,
                                           *plan.commands, plan.color,
                                           pushConstants);
  return true;
}

struct BimDepthOverlayAvailability {
  bool multisampleDraws{false};
  bool needsSingleSample{false};
};

struct NativeHighlightRoute {
  BimLightingOverlayDrawPlan BimLightingOverlayPlan::* plan;
  FrameDrawLists FrameBimResources::* draws;
  bool selection;
  const char *pipeline;
  const char *multisamplePipeline;
};

constexpr std::array kNativeHighlightRoutes{
    NativeHighlightRoute{&BimLightingOverlayPlan::nativePointHover, &FrameBimResources::nativePointDraws,
                         false, kBimPointHighlightOitPipeline, kBimPointHighlightOitMsaaPipeline},
    NativeHighlightRoute{&BimLightingOverlayPlan::nativeCurveHover, &FrameBimResources::nativeCurveDraws,
                         false, kBimFloorPlanOitPipeline, kBimFloorPlanOitMsaaPipeline},
    NativeHighlightRoute{&BimLightingOverlayPlan::nativeCurveStrokeHover, &FrameBimResources::nativeCurveStrokeDraws,
                         false, kBimCurveStrokeHighlightOitPipeline, kBimCurveStrokeHighlightOitMsaaPipeline},
    NativeHighlightRoute{&BimLightingOverlayPlan::nativePointSelection, &FrameBimResources::nativePointDraws,
                         true, kBimPointSelectionOitPipeline, kBimPointSelectionOitMsaaPipeline},
    NativeHighlightRoute{&BimLightingOverlayPlan::nativeCurveSelection, &FrameBimResources::nativeCurveDraws,
                         true, kBimCurveSelectionOitPipeline, kBimCurveSelectionOitMsaaPipeline},
    NativeHighlightRoute{&BimLightingOverlayPlan::nativeCurveStrokeSelection, &FrameBimResources::nativeCurveStrokeDraws,
                         true, kBimCurveStrokeSelectionOitPipeline, kBimCurveStrokeSelectionOitMsaaPipeline},
};

BimDepthOverlayAvailability bimDepthOverlayAvailability(const FrameRecordParams &p,
                                                         bool allowMultisample) {
  BimDepthOverlayAvailability result{};
  const auto technique = p.runtime.activeTechnique;
  const auto &bim = p.bim;
  const auto &markers = bim.coordinationMarkers;
  const auto displayMode = static_cast<ui::GBufferViewMode>(p.debug.displayMode);
  const auto bimSet = p.descriptorSet(technique, "bim-scene-descriptor-set");
  const auto oitSet = p.descriptorSet(technique, "oit-descriptor-set");
  const bool canMultisample = allowMultisample && bimMultisampleGatherReady(p, oitSet) &&
      canSortRasterDisplayOverlays(p, oitSet);
  const auto add = [&](bool active, bool depthTest, const FrameSceneGeometry &geometry,
                       VkDescriptorSet geometrySet, const char *pipeline,
                       const char *additionalPipeline = nullptr) {
    if (!active)
      return;
    const bool supported = canMultisample && depthTest && geometrySet != VK_NULL_HANDLE &&
        geometry.vertexSlice.buffer != VK_NULL_HANDLE && geometry.indexSlice.buffer != VK_NULL_HANDLE &&
        p.pipelineHandle(technique, pipeline) != VK_NULL_HANDLE &&
        (!additionalPipeline || p.pipelineHandle(technique, additionalPipeline) != VK_NULL_HANDLE);
    result.multisampleDraws |= supported;
    result.needsSingleSample |= !supported;
  };

  const auto cap = sectionClipCapStyle(bim, p.debug.lineListWideLinesSupported);
  add(cap.enabled && bim.sectionClipCapGeometry.valid(), true, bim.sectionClipCapGeometry.scene, bimSet,
      kBimSectionCapFillOitMsaaPipeline, kBimSectionCapHatchOitMsaaPipeline);
  add(bim.floorPlan.enabled && hasDrawCommands(bim.floorPlanDrawCommands) &&
          !bimFloorPlanUsesPresentationOverlay(technique, displayMode, bim.floorPlan.depthTest),
      bim.floorPlan.depthTest, bim.scene, bimSet, kBimFloorPlanOitMsaaPipeline);
  add(markers.issueMarkersEnabled && hasDrawCommands(bim.coordinationIssueMarkerDrawCommands),
      markers.depthTest, bim.coordinationMarkerScene, bimSet, kBimIssueMarkerOitMsaaPipeline);
  add(markers.clashMarkersEnabled && !presentsBimXrayClash(p) &&
          hasDrawCommands(bim.coordinationClashMarkerDrawCommands),
      markers.depthTest && markers.clashDepthTest, bim.coordinationMarkerScene, bimSet,
      kBimIssueMarkerOitMsaaPipeline);
  add(bim.sectionPlaneVisual.enabled && hasDrawCommands(bim.sectionPlaneVisualDrawCommands),
      bim.sectionPlaneVisual.depthTest, bim.sectionPlaneVisualScene, bimSet, kBimDepthWireframeOitMsaaPipeline);
  add(hasDrawCommands(bim.draws.hoveredDrawCommands), true, bim.scene, bimSet, kBimIssueMarkerOitMsaaPipeline);
  add(!ui::isOitDiagnosticView(displayMode) && hasDrawCommands(p.draws.hoveredDrawCommands), true, p.scene,
      p.descriptorSet(technique, "scene-descriptor-set"), kBimDepthWireframeOitMsaaPipeline);
  for (const auto &route : kNativeHighlightRoutes) {
    const auto &draws = bim.*route.draws;
    const auto *commands = route.selection ? draws.selectedDrawCommands : draws.hoveredDrawCommands;
    add(hasDrawCommands(commands), true, bim.scene, bimSet, route.multisamplePipeline);
  }
  return result;
}

} // namespace

BimLightingOverlayInputs buildBimLightingOverlayFramePlanInputs(
    const BimLightingOverlayFrameRecordInputs &inputs) {
  return {
      .bimGeometryReady = inputs.bimGeometryReady,
      .wireframeLayoutReady = inputs.wireframeLayout != VK_NULL_HANDLE,
      .wireframePushConstantsReady = inputs.wireframePushConstants != nullptr,
      .wideLinesSupported = inputs.wireframeWideLinesSupported,
      .framebufferWidth = nonzeroExtent(inputs.framebufferExtent.width),
      .framebufferHeight = nonzeroExtent(inputs.framebufferExtent.height),
      .pipelines = bimLightingOverlayPipelineReadiness(inputs.pipelines),
      .points =
          bimLightingOverlayStyleInputs(inputs.points, inputs.draws.points),
      .curves =
          bimLightingOverlayStyleInputs(inputs.curves, inputs.draws.curves),
      .floorPlan = bimLightingFloorPlanOverlayInputs(inputs.floorPlan,
                                                     inputs.draws.floorPlan),
      .sceneHoverCommands = inputs.draws.sceneHover,
      .bimHoverCommands = inputs.draws.bimHover,
      .sceneSelectionCommands = inputs.draws.sceneSelection,
      .bimSelectionCommands = inputs.draws.bimSelection,
      .nativePointHoverCommands = inputs.draws.nativePointHover,
      .nativeCurveHoverCommands = inputs.draws.nativeCurveHover,
      .nativePointSelectionCommands = inputs.draws.nativePointSelection,
      .nativeCurveSelectionCommands = inputs.draws.nativeCurveSelection,
      .nativeCurveStrokeHoverCommands = inputs.draws.nativeCurveStrokeHover,
      .nativeCurveStrokeSelectionCommands = inputs.draws.nativeCurveStrokeSelection,
      .coordinationIssueMarkerCommands =
          inputs.draws.coordinationIssueMarkers,
      .coordinationClashMarkerCommands =
          inputs.draws.coordinationClashMarkers,
      .sectionPlaneVisualCommands = inputs.draws.sectionPlaneVisual,
      .nativePointSize = inputs.nativePointSize,
      .nativeCurveLineWidth = inputs.nativeCurveLineWidth,
      .coordinationMarkerGeometryReady =
          inputs.coordinationMarkerGeometryReady,
      .sectionPlaneVisualGeometryReady =
          inputs.sectionPlaneVisualGeometryReady,
      .coordinationIssueMarkers = bimLightingOverlayStyleInputs(
          inputs.coordinationIssueMarkers, {}),
      .coordinationClashMarkers = bimLightingOverlayStyleInputs(
          inputs.coordinationClashMarkers, {}),
      .sectionPlaneVisual = bimLightingOverlayStyleInputs(
          inputs.sectionPlaneVisual, {})};
}

BimLightingOverlayPlan buildBimLightingOverlayFramePlan(
    const BimLightingOverlayFrameRecordInputs &inputs) {
  return buildBimLightingOverlayPlan(
      buildBimLightingOverlayFramePlanInputs(inputs));
}

bool recordBimLightingOverlayCommands(
    VkCommandBuffer cmd, const BimLightingOverlayRecordInputs &inputs,
    bool *floorPlanRecorded) {
  if (!hasRequiredInputs(inputs)) {
    return false;
  }

  const BimLightingOverlayPlan &plan = *inputs.plan;
  bool recorded = false;
  WireframePushConstants pushConstants = *inputs.wireframePushConstants;

  if ((plan.pointStyle.active || plan.curveStyle.active) &&
      bindGeometryIfReady(cmd, inputs.bim, inputs.wireframeLayout)) {
    recorded |=
        drawStyleOverlayRoutes(cmd, plan.pointStyle, inputs, pushConstants);
    recorded |=
        drawStyleOverlayRoutes(cmd, plan.curveStyle, inputs, pushConstants);
  }

  const bool recordedFloorPlan = drawOverlayPlan(
      cmd, inputs.bim, plan.floorPlan, false, inputs, pushConstants);
  if (floorPlanRecorded != nullptr)
    *floorPlanRecorded = recordedFloorPlan;
  recorded |= recordedFloorPlan;
  recorded |= drawOverlayPlan(cmd, inputs.coordinationMarkers,
                              plan.coordinationIssueMarkers, true, inputs,
                              pushConstants);
  recorded |= drawOverlayPlan(cmd, inputs.coordinationMarkers,
                              plan.coordinationClashMarkers, true, inputs,
                              pushConstants);
  recorded |= drawOverlayPlan(cmd, inputs.sectionPlaneVisual,
                              plan.sectionPlaneVisual, true, inputs,
                              pushConstants);
  recorded |= drawOverlayPlan(cmd, inputs.scene, plan.sceneHover, true, inputs,
                              pushConstants);
  recorded |= drawOverlayPlan(cmd, inputs.bim, plan.bimHover, true, inputs,
                              pushConstants);

  // Native point/curve hover and selection remain CPU-filtered until their
  // primitive visibility moves to GPU-owned compaction.
  recorded |= drawOverlayPlan(cmd, inputs.bim, plan.nativePointHover, false,
                              inputs, pushConstants);
  recorded |= drawOverlayPlan(cmd, inputs.bim, plan.nativeCurveHover, false,
                              inputs, pushConstants);
  recorded |= drawOverlayPlan(cmd, inputs.bim, plan.nativeCurveStrokeHover,
                              false, inputs, pushConstants);

  recorded |= drawSelectionOutline(cmd, inputs.scene,
                                   plan.sceneSelectionOutline, inputs);
  recorded |=
      drawSelectionOutline(cmd, inputs.bim, plan.bimSelectionOutline, inputs);
  recorded |= drawOverlayPlan(cmd, inputs.bim, plan.nativePointSelection, false,
                              inputs, pushConstants);
  recorded |= drawOverlayPlan(cmd, inputs.bim, plan.nativeCurveSelection, false,
                              inputs, pushConstants);
  recorded |= drawOverlayPlan(cmd, inputs.bim, plan.nativeCurveStrokeSelection,
                              false, inputs, pushConstants);
  return recorded;
}

namespace {

bool recordBimLightingOverlayFramePlanCommands(
    VkCommandBuffer cmd, const BimLightingOverlayFrameRecordInputs &inputs,
    const BimLightingOverlayPlan &plan, bool *floorPlanRecorded = nullptr) {
  if (cmd == VK_NULL_HANDLE) {
    return false;
  }

  return recordBimLightingOverlayCommands(
      cmd, {.plan = &plan,
            .pipelines = inputs.pipelines,
            .wireframeLayout = inputs.wireframeLayout,
            .scene = inputs.scene,
            .bim = inputs.bim,
            .coordinationMarkers = inputs.coordinationMarkers,
            .sectionPlaneVisual = inputs.sectionPlaneVisualGeometry,
            .selectionStencilClearAttachment =
                inputs.selectionStencilClearAttachment,
            .selectionStencilClearRect = inputs.selectionStencilClearRect,
            .wireframePushConstants = inputs.wireframePushConstants,
            .debugOverlay = inputs.debugOverlay,
            .wireframeRasterModeSupported = inputs.wireframeRasterModeSupported,
            .wireframeWideLinesSupported = inputs.wireframeWideLinesSupported,
            .lineListWideLinesSupported = inputs.lineListWideLinesSupported},
      floorPlanRecorded);
}

} // namespace

bool recordBimLightingOverlayFrameCommands(
    VkCommandBuffer cmd, const BimLightingOverlayFrameRecordInputs &inputs) {
  return recordBimLightingOverlayFramePlanCommands(
      cmd, inputs, buildBimLightingOverlayFramePlan(inputs));
}

bool hasBimRasterDisplayOverlays(const FrameRecordParams &p, bool omitSupportedMultisampleOverlays) {
  if (p.screenshot.sceneLinear || !p.pushConstants.wireframe)
    return false;

  if (bimDepthOverlayAvailability(p, omitSupportedMultisampleOverlays).needsSingleSample)
    return true;

  const auto &bim = p.bim;
  const auto pointDraws = primitiveDrawLists(bim.pointDraws);
  const auto curveDraws = primitiveDrawLists(bim.curveDraws);
  const auto &points = bim.primitivePasses.pointCloud;
  const auto &curves = bim.primitivePasses.curves;
  const bool previewPoints = points.enabled && points.placeholderRangePreviewEnabled &&
      !hasBimPrimitivePassDrawCommands(primitiveDrawLists(bim.nativePointDraws));
  const bool previewCurves = curves.enabled && curves.placeholderRangePreviewEnabled &&
      !hasBimPrimitivePassDrawCommands(primitiveDrawLists(bim.nativeCurveDraws));
  if (((bim.pointCurveStyle.points.enabled || previewPoints) &&
       hasBimPrimitivePassDrawCommands(pointDraws)) ||
      ((bim.pointCurveStyle.curves.enabled || previewCurves) &&
       hasBimPrimitivePassDrawCommands(curveDraws)))
    return true;

  const auto mode = static_cast<ui::GBufferViewMode>(p.debug.displayMode);
  if (!ui::isOitDiagnosticView(mode) &&
      ((hasDrawCommands(p.draws.selectedDrawCommands) &&
        !(omitSupportedMultisampleOverlays && hasSelectedMeshGeometry(p, false) && meshSelectionPresentationReady(p))) ||
       (hasDrawCommands(bim.draws.selectedDrawCommands) && !presentsBimMeshSelection(p))))
    return true;

  return false;
}

bool hasBimNativeOitDrawCommands(const FrameRecordParams &p) {
  const auto &bim = p.bim;
  const auto &points = bim.primitivePasses.pointCloud;
  const auto &curves = bim.primitivePasses.curves;
  return hasDepthTestedNativePrimitive(points.enabled, points.depthTest,
                                      primitiveDrawLists(bim.nativePointDraws)) ||
         hasDepthTestedNativePrimitive(curves.enabled, curves.depthTest,
                                      primitiveDrawLists(bim.nativeCurveDraws)) ||
         hasDepthTestedNativePrimitive(curves.enabled, curves.depthTest,
                                      primitiveDrawLists(bim.nativeCurveStrokeDraws));
}

bool hasBimNativeDrawsRequiringSingleSample(const FrameRecordParams &p, bool allowMultisample) {
  const auto technique = p.runtime.activeTechnique;
  const auto &bim = p.bim;
  const auto &points = bim.primitivePasses.pointCloud;
  const auto &curves = bim.primitivePasses.curves;
  const bool canMultisample = allowMultisample &&
      bimMultisampleGatherReady(p, p.descriptorSet(technique, "oit-descriptor-set")) &&
      hasBimPrimitiveFramePassGeometry({.sceneDescriptorSet = p.descriptorSet(technique, "bim-scene-descriptor-set"),
                                        .vertexSlice = bim.scene.vertexSlice, .indexSlice = bim.scene.indexSlice});
  const auto needsFallback = [&](bool enabled, bool depthTest, const FrameDrawLists &draws, const char *pipeline) {
    return enabled && hasBimPrimitivePassDrawCommands(primitiveDrawLists(draws)) &&
        (!canMultisample || !depthTest || p.pipelineHandle(technique, pipeline) == VK_NULL_HANDLE);
  };
  return needsFallback(points.enabled, points.depthTest, bim.nativePointDraws, kBimNativePointOitMsaaPipeline) ||
         needsFallback(curves.enabled, curves.depthTest, bim.nativeCurveDraws, kBimNativeCurveOitMsaaPipeline) ||
         needsFallback(curves.enabled, curves.depthTest, bim.nativeCurveStrokeDraws, kBimNativeCurveStrokeOitMsaaPipeline);
}

bool hasMultisampleBimOverlayDraws(const FrameRecordParams &p) {
  return p.pushConstants.wireframe && bimDepthOverlayAvailability(p, true).multisampleDraws;
}

void recordMultisampleBimOverlays(VkCommandBuffer cmd, const FrameRecordParams &p,
                                 VkDescriptorSet oitSet,
                                 const DebugOverlayRenderer &debugOverlay) {
  if (cmd == VK_NULL_HANDLE || !bimMultisampleGatherReady(p, oitSet) ||
      (!hasMultisampleBimOverlayDraws(p) && !hasBimNativeOitDrawCommands(p)))
    return;

  WireframePushConstants pushConstants = *p.pushConstants.wireframe;
  if (p.pushConstants.bindless) {
    pushConstants.sectionPlaneEnabled = p.pushConstants.bindless->sectionPlaneEnabled;
    pushConstants.sectionPlane = p.pushConstants.bindless->sectionPlane;
  }
  const auto technique = p.runtime.activeTechnique;
  const auto nativePipeline = [&](const char *hover, const char *selection) {
    return choosePipeline(p.pipelineHandle(technique, hover), p.pipelineHandle(technique, selection));
  };
  recordBimRasterOverlays(cmd, p,
      {.sceneDescriptorSet = p.descriptorSet(technique, "scene-descriptor-set"),
       .bimDescriptorSet = p.descriptorSet(technique, "bim-scene-descriptor-set"),
       .wireframeLayout = p.pipelineLayout(RenderTechniqueId::ForwardRaster, kBimNativeOitLayout),
       .pipelines = {.bimPointCloudDepth = nativePipeline(kBimPointHighlightOitMsaaPipeline,
                                                        kBimPointSelectionOitMsaaPipeline),
                     .bimCurveDepth = nativePipeline(kBimFloorPlanOitMsaaPipeline, kBimCurveSelectionOitMsaaPipeline),
                     .bimCurveStrokeDepth = nativePipeline(kBimCurveStrokeHighlightOitMsaaPipeline,
                                                           kBimCurveStrokeSelectionOitMsaaPipeline)},
       .wireframePushConstants = &pushConstants, .debugOverlay = &debugOverlay, .nativeOitSet = oitSet},
      BimRasterOverlayPhase::MultisampleOit);
}

void recordBimRasterOverlays(VkCommandBuffer cmd, const FrameRecordParams &p,
                             const BimRasterOverlayRecordInputs &inputs,
                             BimRasterOverlayPhase phase) {
  const auto &bim = p.bim;
  const bool multisample = phase == BimRasterOverlayPhase::MultisampleOit;
  const bool display = !p.screenshot.sceneLinear && !multisample && phase != BimRasterOverlayPhase::Native;
  const bool native = phase != BimRasterOverlayPhase::Display;
  if (!display && !native)
    return;
  const auto &floorPlan = bim.floorPlan;
  const auto &markers = bim.coordinationMarkers;
  const auto displayMode = static_cast<ui::GBufferViewMode>(p.debug.displayMode);
  const bool lineListWideLinesSupported = p.debug.lineListWideLinesSupported;
  const VkPipelineLayout oitLayout =
      inputs.nativeOitSet != VK_NULL_HANDLE
          ? p.pipelineLayout(RenderTechniqueId::ForwardRaster, kBimNativeOitLayout)
          : VK_NULL_HANDLE;
  const bool sortDisplayOverlays = oitLayout != VK_NULL_HANDLE &&
      canSortRasterDisplayOverlays(p, inputs.nativeOitSet) &&
      inputs.wireframePushConstants && inputs.debugOverlay;
  const auto overlayPipeline = [&](const char *singleSampleName, const char *multisampleName) {
    return multisample ? p.pipelineHandle(p.runtime.activeTechnique, multisampleName)
                       : p.pipelineHandle(RenderTechniqueId::ForwardRaster, singleSampleName);
  };

  const auto capStyle = sectionClipCapStyle(bim, lineListWideLinesSupported);
  if (capStyle.enabled) {
    const VkPipeline fillOit = sortDisplayOverlays
        ? overlayPipeline(kBimSectionCapFillOitPipeline, kBimSectionCapFillOitMsaaPipeline)
        : VK_NULL_HANDLE;
    const VkPipeline hatchOit = sortDisplayOverlays
        ? overlayPipeline(kBimSectionCapHatchOitPipeline, kBimSectionCapHatchOitMsaaPipeline)
        : VK_NULL_HANDLE;
    const bool sortCap = fillOit != VK_NULL_HANDLE && hatchOit != VK_NULL_HANDLE;
    if (sortCap ? native : display) {
      const auto &cap = bim.sectionClipCapGeometry.scene;
      (void)recordBimSectionClipCapFramePassCommands(
          cmd, {.style = capStyle,
                .geometry = {.sceneDescriptorSet = inputs.bimDescriptorSet,
                             .vertexSlice = cap.vertexSlice,
                             .indexSlice = cap.indexSlice,
                             .indexType = cap.indexType},
                .fillPipeline = sortCap ? fillOit : inputs.capFill,
                .hatchPipeline = sortCap ? hatchOit : inputs.capHatch,
                .wireframeLayout = sortCap ? oitLayout : inputs.wireframeLayout,
                .pushConstants = inputs.wireframePushConstants,
                .debugOverlay = inputs.debugOverlay,
                .oitDescriptorSet = sortCap ? inputs.nativeOitSet : VK_NULL_HANDLE});
    }
  }

  const BimPrimitivePassGeometryBinding primitiveGeometry{
      .sceneDescriptorSet = inputs.bimDescriptorSet,
      .vertexSlice = bim.scene.vertexSlice,
      .indexSlice = bim.scene.indexSlice,
      .indexType = bim.scene.indexType};
  const auto recordPrimitive = [&](BimPrimitiveFramePassRecordInputs primitive,
                                   const char *oitPipelineName, const char *multisampleName) {
    primitive.geometry = primitiveGeometry;
    primitive.wireframeLayout = inputs.wireframeLayout;
    primitive.pushConstants = inputs.wireframePushConstants;
    primitive.debugOverlay = inputs.debugOverlay;
    primitive.bimManager = p.services.bimManager;
    const VkPipeline oitPipeline = native && oitLayout != VK_NULL_HANDLE &&
        hasDepthTestedNativePrimitive(primitive.style.enabled, primitive.style.depthTest, primitive.nativeDraws)
        ? overlayPipeline(oitPipelineName, multisampleName) : VK_NULL_HANDLE;
    if (multisample && oitPipeline == VK_NULL_HANDLE)
      return;
    if (oitPipeline != VK_NULL_HANDLE) {
      primitive.pipelines.depth = oitPipeline;
      primitive.wireframeLayout = oitLayout;
      primitive.oitDescriptorSet = inputs.nativeOitSet;
    }
    (void)recordBimPrimitiveFramePassCommands(cmd, primitive);
  };

  const auto bimGeometry = overlayGeometry(inputs.bimDescriptorSet, bim.scene);
  const auto markerGeometry = overlayGeometry(inputs.bimDescriptorSet, bim.coordinationMarkerScene);
  const auto sortedOverlayPipeline = [&](const BimLightingOverlayFrameStyleState &style,
                                         const BimLightingOverlayGeometryBinding &geometry,
                                         const std::vector<DrawCommand> *commands,
                                         const char *pipelineName,
                                         const char *multisampleName) {
    return sortDisplayOverlays && style.enabled && style.depthTest && hasDrawCommands(commands) &&
        geometry.descriptorSet != VK_NULL_HANDLE && geometry.vertexSlice.buffer != VK_NULL_HANDLE &&
        geometry.indexSlice.buffer != VK_NULL_HANDLE
        ? overlayPipeline(pipelineName, multisampleName) : VK_NULL_HANDLE;
  };
  const auto recordSortedOverlay = [&](VkPipeline pipeline,
                                       const BimLightingOverlayFrameStyleState &style,
                                       const BimLightingOverlayGeometryBinding &geometry,
                                       const std::vector<DrawCommand> *commands,
                                       bool useRasterLineWidth,
                                       const WireframePushConstants *pushConstants = nullptr) {
    if (!native || pipeline == VK_NULL_HANDLE)
      return false;
    // Insert display fragments at their own depth. In Deferred, the same
    // eligibility check also suppresses drawing them after reflections.
    return recordDepthSortedOverlay(cmd, {
        .depthPipeline = pipeline,
        .wireframeLayout = oitLayout,
        .sceneDescriptorSet = geometry.descriptorSet,
        .vertexSlice = geometry.vertexSlice,
        .indexSlice = geometry.indexSlice,
        .indexType = geometry.indexType,
        .pushConstants = pushConstants ? pushConstants : inputs.wireframePushConstants,
        .debugOverlay = inputs.debugOverlay,
        .recordLineWidth = useRasterLineWidth,
        .wideLinesSupported = lineListWideLinesSupported,
        .oitDescriptorSet = inputs.nativeOitSet}, style, commands);
  };

  BimLightingOverlayFrameStyleState floorPlanStyle{
      .enabled = floorPlan.enabled,
      .depthTest = floorPlan.depthTest, .color = floorPlan.color,
      .opacity = floorPlan.opacity, .lineWidth = floorPlan.lineWidth};
  const auto floorPlanOit = sortedOverlayPipeline(floorPlanStyle, bimGeometry, bim.floorPlanDrawCommands,
      kBimFloorPlanOitPipeline, kBimFloorPlanOitMsaaPipeline);
  if (recordSortedOverlay(floorPlanOit, floorPlanStyle, bimGeometry, bim.floorPlanDrawCommands, true) &&
      p.screenshot.bimFloorPlanRecording)
    *p.screenshot.bimFloorPlanRecording = multisample ? FrameBimFloorPlanRecording::OitMsaa
                                                     : FrameBimFloorPlanRecording::Oit;

  BimLightingOverlayFrameStyleState issueMarkerStyle{
      .enabled = markers.issueMarkersEnabled, .depthTest = markers.depthTest, .color = markers.issueColor,
      .opacity = markers.issueOpacity, .lineWidth = markers.issueLineWidth};
  const auto issueMarkerOit = sortedOverlayPipeline(
      issueMarkerStyle, markerGeometry, bim.coordinationIssueMarkerDrawCommands,
      kBimIssueMarkerOitPipeline, kBimIssueMarkerOitMsaaPipeline);
  recordSortedOverlay(issueMarkerOit, issueMarkerStyle, markerGeometry,
                      bim.coordinationIssueMarkerDrawCommands, false);

  BimLightingOverlayFrameStyleState clashMarkerStyle{
      .enabled = markers.clashMarkersEnabled && !presentsBimXrayClash(p),
      .depthTest = markers.depthTest && markers.clashDepthTest,
      .color = markers.clashColor,
      .opacity = markers.clashOpacity,
      .lineWidth = markers.clashLineWidth};
  const auto clashMarkerOit = sortedOverlayPipeline(
      clashMarkerStyle, markerGeometry, bim.coordinationClashMarkerDrawCommands,
      kBimIssueMarkerOitPipeline, kBimIssueMarkerOitMsaaPipeline);
  recordSortedOverlay(clashMarkerOit, clashMarkerStyle, markerGeometry,
                      bim.coordinationClashMarkerDrawCommands, false);

  const auto *bimHoverDraws = bim.draws.hoveredDrawCommands;
  const BimLightingOverlayFrameStyleState meshHoverStyle{
      .enabled = true, .color = kHoverColor, .opacity = kMeshHoverOpacity,
      .lineWidth = rasterBimLightingOverlayLineWidth(kMeshHoverLineWidth,
                                                     p.debug.wireframeWideLinesSupported)};
  const auto bimHoverOit = sortedOverlayPipeline(
      meshHoverStyle, bimGeometry, bimHoverDraws, kBimIssueMarkerOitPipeline, kBimIssueMarkerOitMsaaPipeline);
  recordSortedOverlay(bimHoverOit, meshHoverStyle, bimGeometry, bimHoverDraws, false);
  if (multisample) {
    const auto sceneGeometry = overlayGeometry(inputs.sceneDescriptorSet, p.scene);
    const auto *sceneHoverDraws = p.draws.hoveredDrawCommands;
    const auto sceneHoverOit = sortedOverlayPipeline(meshHoverStyle, sceneGeometry, sceneHoverDraws,
        kBimDepthWireframeOitPipeline, kBimDepthWireframeOitMsaaPipeline);
    recordSortedOverlay(sceneHoverOit, meshHoverStyle, sceneGeometry, sceneHoverDraws,
                        p.debug.wireframeRasterModeSupported);
  }

  const auto &points = bim.primitivePasses.pointCloud;
  const auto nativePointDraws = primitiveDrawLists(bim.nativePointDraws);
  // The all-in-one route already gives native draws precedence over placeholders.
  if (native || !hasBimPrimitivePassDrawCommands(nativePointDraws)) {
    recordPrimitive(
        {.style = {.kind = BimPrimitivePassKind::Points,
                   .enabled = points.enabled,
                   .depthTest = points.depthTest,
                   .placeholderRangePreviewEnabled =
                       display && points.placeholderRangePreviewEnabled,
                   .nativeDrawsUseGpuVisibility = bim.nativePointDrawsUseGpuVisibility,
                   .opacity = points.opacity,
                   .primitiveSize = points.pointSize,
                   .color = points.color},
         .placeholderDraws = primitiveDrawLists(bim.pointDraws),
         .nativeDraws = nativePointDraws,
         .pipelines = {.depth = inputs.pipelines.bimPointCloudDepth,
                       .noDepth = inputs.pointCloudNoDepth}},
        kBimNativePointOitPipeline, kBimNativePointOitMsaaPipeline);
  }

  const auto &curves = bim.primitivePasses.curves;
  const auto nativeCurveDraws = primitiveDrawLists(bim.nativeCurveDraws);
  if (native || !hasBimPrimitivePassDrawCommands(nativeCurveDraws)) {
    recordPrimitive(
        {.style = {.kind = BimPrimitivePassKind::Curves,
                   .enabled = curves.enabled,
                   .depthTest = curves.depthTest,
                   .placeholderRangePreviewEnabled =
                       display && curves.placeholderRangePreviewEnabled,
                   .nativeDrawsUseGpuVisibility = bim.nativeCurveDrawsUseGpuVisibility,
                   .opacity = curves.opacity,
                   .primitiveSize = curves.lineWidth,
                   .color = curves.color,
                   .recordLineWidth = true,
                   .wideLinesSupported = lineListWideLinesSupported},
         .placeholderDraws = primitiveDrawLists(bim.curveDraws),
         .nativeDraws = nativeCurveDraws,
         .pipelines = {.depth = inputs.pipelines.bimCurveDepth,
                       .noDepth = inputs.curveNoDepth}},
        kBimNativeCurveOitPipeline, kBimNativeCurveOitMsaaPipeline);
  }

  if (native) {
    recordPrimitive(
        {.style = {.kind = BimPrimitivePassKind::CurveStrokes,
                   .enabled = curves.enabled,
                   .depthTest = curves.depthTest,
                   .nativeDrawsUseGpuVisibility = bim.nativeCurveStrokeDrawsUseGpuVisibility,
                   .opacity = curves.opacity,
                   .color = curves.color},
         .nativeDraws = primitiveDrawLists(bim.nativeCurveStrokeDraws),
         .pipelines = {.depth = inputs.pipelines.bimCurveStrokeDepth,
                       .noDepth = inputs.curveStrokeNoDepth}},
        kBimNativeCurveStrokeOitPipeline, kBimNativeCurveStrokeOitMsaaPipeline);
  }

  if (!display && !sortDisplayOverlays) {
    return;
  }

  const auto &pointStyle = bim.pointCurveStyle.points;
  const auto &curveStyle = bim.pointCurveStyle.curves;
  const auto &plane = bim.sectionPlaneVisual;
  const auto planeGeometry = overlayGeometry(inputs.bimDescriptorSet,
                                             bim.sectionPlaneVisualScene);
  BimLightingOverlayFrameStyleState planeStyle{
      .enabled = plane.enabled, .depthTest = plane.depthTest, .color = plane.color,
      .opacity = plane.opacity, .lineWidth = plane.lineWidth};
  const VkPipeline planeOit = sortedOverlayPipeline(
      planeStyle, planeGeometry, bim.sectionPlaneVisualDrawCommands,
      kBimDepthWireframeOitPipeline, kBimDepthWireframeOitMsaaPipeline);
  if (planeOit != VK_NULL_HANDLE) {
    WireframePushConstants planePush = *inputs.wireframePushConstants;
    planePush.sectionPlaneEnabled = 0u;
    recordSortedOverlay(planeOit, planeStyle, planeGeometry, bim.sectionPlaneVisualDrawCommands,
                        p.debug.wireframeRasterModeSupported, &planePush);
    planeStyle.enabled = false;
  }
  const VkClearAttachment selectionClear{
      .aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT,
      .clearValue = {.depthStencil = {0.0f, 0u}}};
  const VkClearRect selectionRect{
      .rect = {.offset = {0, 0}, .extent = inputs.extent},
      .baseArrayLayer = 0u,
      .layerCount = 1u};
  floorPlanStyle.enabled = floorPlanStyle.enabled && floorPlanOit == VK_NULL_HANDLE &&
      !bimFloorPlanUsesPresentationOverlay(p.runtime.activeTechnique, displayMode, floorPlan.depthTest);
  issueMarkerStyle.enabled = issueMarkerStyle.enabled && issueMarkerOit == VK_NULL_HANDLE;
  clashMarkerStyle.enabled = clashMarkerStyle.enabled && clashMarkerOit == VK_NULL_HANDLE;
  const BimLightingOverlayFrameRecordInputs overlay{
    .bimGeometryReady = hasBimPrimitiveFramePassGeometry(primitiveGeometry),
    .framebufferExtent = inputs.extent,
    .points = {.enabled = pointStyle.enabled,
               .depthTest = pointStyle.depthTest,
               .color = pointStyle.color,
               .opacity = pointStyle.opacity,
               .lineWidth = pointStyle.pointSize},
    .curves = {.enabled = curveStyle.enabled,
               .depthTest = curveStyle.depthTest,
               .color = curveStyle.color,
               .opacity = curveStyle.opacity,
               .lineWidth = curveStyle.lineWidth},
    .floorPlan = floorPlanStyle,
    .coordinationIssueMarkers = issueMarkerStyle,
    .coordinationClashMarkers = clashMarkerStyle,
    .sectionPlaneVisual = planeStyle,
    .draws = {.points = overlayDrawLists(bim.pointDraws),
              .curves = overlayDrawLists(bim.curveDraws),
              .floorPlan = bim.floorPlanDrawCommands,
              .sceneHover = p.draws.hoveredDrawCommands,
              .bimHover = bimHoverOit == VK_NULL_HANDLE ? bimHoverDraws : nullptr,
              .sceneSelection = p.draws.selectedDrawCommands,
              .bimSelection = presentsBimMeshSelection(p) ? nullptr : bim.draws.selectedDrawCommands,
              .nativePointHover = bim.nativePointDraws.hoveredDrawCommands,
              .nativeCurveHover = bim.nativeCurveDraws.hoveredDrawCommands,
              .nativePointSelection = bim.nativePointDraws.selectedDrawCommands,
              .nativeCurveSelection = bim.nativeCurveDraws.selectedDrawCommands,
              .nativeCurveStrokeHover =
                  bim.nativeCurveStrokeDraws.hoveredDrawCommands,
              .nativeCurveStrokeSelection =
                  bim.nativeCurveStrokeDraws.selectedDrawCommands,
              .coordinationIssueMarkers = bim.coordinationIssueMarkerDrawCommands,
              .coordinationClashMarkers = bim.coordinationClashMarkerDrawCommands,
              .sectionPlaneVisual = bim.sectionPlaneVisualDrawCommands},
    .nativePointSize = points.pointSize,
    .nativeCurveLineWidth = curves.lineWidth,
    .coordinationMarkerGeometryReady =
        markerGeometry.descriptorSet != VK_NULL_HANDLE &&
        markerGeometry.vertexSlice.buffer != VK_NULL_HANDLE &&
        markerGeometry.indexSlice.buffer != VK_NULL_HANDLE,
    .sectionPlaneVisualGeometryReady =
        planeGeometry.descriptorSet != VK_NULL_HANDLE &&
        planeGeometry.vertexSlice.buffer != VK_NULL_HANDLE &&
        planeGeometry.indexSlice.buffer != VK_NULL_HANDLE,
    .pipelines = inputs.pipelines,
    .wireframeLayout = inputs.wireframeLayout,
    .scene = overlayGeometry(inputs.sceneDescriptorSet, p.scene),
    .bim = bimGeometry,
    .coordinationMarkers = markerGeometry,
    .sectionPlaneVisualGeometry = planeGeometry,
    .selectionStencilClearAttachment = selectionClear,
    .selectionStencilClearRect = selectionRect,
    .wireframePushConstants = inputs.wireframePushConstants,
    .debugOverlay = inputs.debugOverlay,
    .wireframeRasterModeSupported = p.debug.wireframeRasterModeSupported,
    .wireframeWideLinesSupported = p.debug.wireframeWideLinesSupported,
    .lineListWideLinesSupported = lineListWideLinesSupported};
  auto plan = buildBimLightingOverlayFramePlan(overlay);
  if (sortDisplayOverlays) {
    for (const auto &route : kNativeHighlightRoutes) {
      auto &highlight = plan.*route.plan;
      const BimLightingOverlayFrameStyleState style{
          .enabled = highlight.active, .color = highlight.color,
          .opacity = highlight.opacity, .lineWidth = highlight.drawLineWidth};
      const auto pipeline = sortedOverlayPipeline(style, bimGeometry,
                                                  highlight.commands, route.pipeline, route.multisamplePipeline);
      recordSortedOverlay(pipeline, style, bimGeometry, highlight.commands,
                          highlight.rasterLineWidthApplies);
      if (pipeline != VK_NULL_HANDLE)
        highlight.active = false;
    }
  }
  if (display) {
    bool floorPlanRecorded = false;
    (void)recordBimLightingOverlayFramePlanCommands(cmd, overlay, plan, &floorPlanRecorded);
    if (floorPlanRecorded && p.screenshot.bimFloorPlanRecording)
      *p.screenshot.bimFloorPlanRecording = FrameBimFloorPlanRecording::SceneColor;
  }
}

void recordBimPresentationLineOverlays(VkCommandBuffer cmd, const FrameRecordParams &p,
                                        VkExtent2D extent, const DebugOverlayRenderer *debugOverlay,
                                        bool resolvedDepthAvailable) {
  const auto &style = p.bim.floorPlan;
  const auto technique = p.runtime.activeTechnique;
  const auto mode = static_cast<ui::GBufferViewMode>(p.debug.displayMode);
  const bool reference = isReferenceRayTechnique(technique);
  const bool overviewTile = !reference && mode == ui::GBufferViewMode::Overview;
  const bool floorPlan = style.enabled && hasDrawCommands(p.bim.floorPlanDrawCommands) &&
      bimFloorPlanUsesPresentationOverlay(technique, mode, style.depthTest);
  const auto &service = p.bim.serviceRoutes;
  const bool routes = std::ranges::any_of(service.drawCommands, [](const auto &draws) { return !draws.empty(); });
  if (p.screenshot.sceneLinear || (!floorPlan && !routes) ||
      !p.pushConstants.wireframe || !debugOverlay) {
    return;
  }

  const auto layout = forwardRasterPipelineLayout(p, ForwardRasterPipelineLayoutId::BimFloorPlanDisplay);
  const auto bimSet = p.descriptorSet(reference ? RenderTechniqueId::ForwardRaster : technique,
                                      "bim-scene-descriptor-set");
  if (layout == VK_NULL_HANDLE || bimSet == VK_NULL_HANDLE) {
    return;
  }

  WireframePushConstants pushConstants = *p.pushConstants.wireframe;
  if (!reference)
    pushConstants.viewFlags = kWireframeUnjitteredCamera;
  if (p.pushConstants.bindless) {
    pushConstants.sectionPlaneEnabled = p.pushConstants.bindless->sectionPlaneEnabled;
    pushConstants.sectionPlane = p.pushConstants.bindless->sectionPlane;
  }

  const auto recordLines = [&](const BimLightingOverlayGeometryBinding &geometry,
                               const std::vector<DrawCommand> *commands,
                               const FrameBimFloorPlanOverlayState &lineStyle,
                               bool overview) {
    if (geometry.vertexSlice.buffer == VK_NULL_HANDLE ||
        geometry.indexSlice.buffer == VK_NULL_HANDLE ||
        (lineStyle.depthTest && (!resolvedDepthAvailable ||
         !bindBimPresentationDepth(cmd, p, extent, layout, pushConstants))) ||
        (overview && !recordOverviewLitTileViewport(cmd, extent))) {
      return false;
    }
    const glm::vec3 color = p.postProcess.encodeSrgbOutput
        ? glm::convertLinearToSRGB(lineStyle.color, 2.4f) : lineStyle.color;
    const bool recorded = recordBimLightingOverlayFrameCommands(cmd, {
        .bimGeometryReady = true,
        .framebufferExtent = extent,
        .floorPlan = {.enabled = true,
                      .depthTest = lineStyle.depthTest,
                      .color = color,
                      .opacity = lineStyle.opacity,
                      .lineWidth = overview ? overviewLitTileLineWidth(lineStyle.lineWidth) : lineStyle.lineWidth},
        .draws = {.floorPlan = commands},
        .pipelines = {.bimFloorPlanDepth = forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimFloorPlanDisplayDepth),
                      .bimFloorPlanNoDepth = forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimFloorPlanDisplayNoDepth)},
        .wireframeLayout = layout,
        .bim = geometry,
        .wireframePushConstants = &pushConstants,
        .debugOverlay = debugOverlay,
        .lineListWideLinesSupported = p.debug.lineListWideLinesSupported});
    if (overview)
      recordSceneViewportAndScissor(cmd, extent);
    return recorded;
  };

  if (floorPlan &&
      recordLines(overlayGeometry(bimSet, p.bim.scene), p.bim.floorPlanDrawCommands,
                  style, overviewTile) &&
      p.screenshot.bimFloorPlanRecording) {
    *p.screenshot.bimFloorPlanRecording = FrameBimFloorPlanRecording::Presentation;
  }
  if (routes) {
    // A diagrammed centerline stays visible inside the represented pipe or
    // cable tray. The existing line shader still clips against scene planes.
    const BimLightingOverlayGeometryBinding geometry{
        .descriptorSet = bimSet, .vertexSlice = service.vertexSlice,
        .indexSlice = service.indexSlice, .indexType = VK_INDEX_TYPE_UINT32};
    constexpr std::array colors{glm::vec3(0.035f, 0.57f, 0.84f),
                                glm::vec3(1.0f, 0.36f, 0.03f)};
    pushConstants.useObjectColor = 0u;
    for (size_t discipline = 0; discipline < service.drawCommands.size(); ++discipline) {
      if (!service.drawCommands[discipline].empty()) {
        recordLines(geometry, &service.drawCommands[discipline],
                    {.enabled = true, .depthTest = false, .color = colors[discipline],
                      .opacity = 1.0f, .lineWidth = 3.0f}, overviewTile);
      }
    }
  }
}

bool hasReferenceBimSectionOverlays(const FrameRecordParams &p) {
  const auto &bim = p.bim;
  return isReferenceRayTechnique(p.runtime.activeTechnique) && !p.screenshot.sceneLinear &&
      ((bim.sectionPlaneVisual.enabled && hasDrawCommands(bim.sectionPlaneVisualDrawCommands)) ||
       bim.sectionClipCapGeometry.valid());
}

void recordReferenceBimSectionOverlays(VkCommandBuffer cmd, const FrameRecordParams &p,
                                       VkExtent2D extent, const DebugOverlayRenderer *debugOverlay) {
  if (!hasReferenceBimSectionOverlays(p) || !p.pushConstants.wireframe || !debugOverlay)
    return;

  const auto layout = forwardRasterPipelineLayout(p, ForwardRasterPipelineLayoutId::BimFloorPlanDisplay);
  const auto bimSet = forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::BimScene);
  if (layout == VK_NULL_HANDLE || bimSet == VK_NULL_HANDLE)
    return;

  WireframePushConstants pushConstants = *p.pushConstants.wireframe;
  if (!bindBimPresentationDepth(cmd, p, extent, layout, pushConstants))
    return;

  const auto &bim = p.bim;
  const auto &cap = bim.sectionClipCapGeometry.scene;
  (void)recordBimSectionClipCapFramePassCommands(cmd, {
      .style = sectionClipCapStyle(bim, p.debug.lineListWideLinesSupported),
      .geometry = {.sceneDescriptorSet = bimSet, .vertexSlice = cap.vertexSlice,
                   .indexSlice = cap.indexSlice, .indexType = cap.indexType},
      .fillPipeline = forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimSectionDisplayFill),
      .hatchPipeline = forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimFloorPlanDisplayDepth),
      .wireframeLayout = layout,
      .pushConstants = &pushConstants,
      .debugOverlay = debugOverlay,
      .encodeSrgbOutput = p.postProcess.encodeSrgbOutput});

  const auto &plane = bim.sectionPlaneVisual;
  const auto planeGeometry = overlayGeometry(bimSet, bim.sectionPlaneVisualScene);
  (void)recordBimLightingOverlayFrameCommands(cmd, {
      .framebufferExtent = extent,
      .sectionPlaneVisual = {.enabled = plane.enabled, .depthTest = true,
                             .color = p.postProcess.encodeSrgbOutput
                                 ? glm::convertLinearToSRGB(plane.color, 2.4f) : plane.color,
                             .opacity = plane.opacity, .lineWidth = plane.lineWidth},
      .draws = {.sectionPlaneVisual = bim.sectionPlaneVisualDrawCommands},
      .sectionPlaneVisualGeometryReady = planeGeometry.vertexSlice.buffer != VK_NULL_HANDLE &&
                                         planeGeometry.indexSlice.buffer != VK_NULL_HANDLE,
      .pipelines = {.wireframeDepth = forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimSectionDisplayGridDepth)},
      .wireframeLayout = layout,
      .sectionPlaneVisualGeometry = planeGeometry,
      .wireframePushConstants = &pushConstants,
      .debugOverlay = debugOverlay,
      .wireframeRasterModeSupported = p.debug.wireframeRasterModeSupported,
      .wireframeWideLinesSupported = p.debug.wireframeWideLinesSupported});
}

void recordReferenceBimNativePrimitives(VkCommandBuffer cmd, const FrameRecordParams &p,
                                       VkExtent2D extent, const DebugOverlayRenderer *debugOverlay,
                                       bool resolvedDepthAvailable) {
  if (!referenceLitPresentationView(p) || !p.pushConstants.wireframe || !debugOverlay ||
      !resolvedDepthAvailable)
    return;

  const auto &bim = p.bim;
  const BimPrimitivePassGeometryBinding geometry{
      .sceneDescriptorSet = forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::BimScene),
      .vertexSlice = bim.scene.vertexSlice,
      .indexSlice = bim.scene.indexSlice,
      .indexType = bim.scene.indexType};
  const auto layout = forwardRasterPipelineLayout(p, ForwardRasterPipelineLayoutId::BimFloorPlanDisplay);
  if (!layout || !hasBimPrimitiveFramePassGeometry(geometry))
    return;

  auto pushConstants = referenceWireframeConstants(p);
  if (p.postProcess.encodeSrgbOutput)
    pushConstants.viewFlags |= kWireframeEncodeSrgb;
  if (!bindBimPresentationDepth(cmd, p, extent, layout, pushConstants))
    return;

  const auto recordPrimitive = [&](BimPrimitiveFramePassStyle style, const FrameDrawLists &draws,
                                   ForwardRasterPipelineId pipeline) {
    (void)recordBimPrimitiveFramePassCommands(cmd, {
        .style = style,
        .nativeDraws = primitiveDrawLists(draws),
        .geometry = geometry,
        .pipelines = {.depth = forwardRasterPipelineHandle(p, pipeline)},
        .wireframeLayout = layout,
        .pushConstants = &pushConstants,
        .debugOverlay = debugOverlay,
        .bimManager = p.services.bimManager});
  };

  const auto &points = bim.primitivePasses.pointCloud;
  recordPrimitive({.kind = BimPrimitivePassKind::Points,
                   .enabled = points.enabled,
                   .nativeDrawsUseGpuVisibility = bim.nativePointDrawsUseGpuVisibility,
                   .opacity = points.opacity,
                   .primitiveSize = points.pointSize,
                   .color = points.color},
                  bim.nativePointDraws, ForwardRasterPipelineId::BimPointCloudDisplayDepth);
  const auto &curves = bim.primitivePasses.curves;
  recordPrimitive({.kind = BimPrimitivePassKind::Curves,
                   .enabled = curves.enabled,
                   .nativeDrawsUseGpuVisibility = bim.nativeCurveDrawsUseGpuVisibility,
                   .opacity = curves.opacity,
                   .primitiveSize = curves.lineWidth,
                   .color = curves.color,
                   .recordLineWidth = true,
                   .wideLinesSupported = p.debug.lineListWideLinesSupported},
                  bim.nativeCurveDraws, ForwardRasterPipelineId::BimFloorPlanDisplayDepth);
  recordPrimitive({.kind = BimPrimitivePassKind::CurveStrokes,
                   .enabled = curves.enabled,
                   .nativeDrawsUseGpuVisibility = bim.nativeCurveStrokeDrawsUseGpuVisibility,
                   .opacity = curves.opacity,
                   .color = curves.color},
                  bim.nativeCurveStrokeDraws, ForwardRasterPipelineId::BimSectionDisplayFill);
}

bool referenceBimMarkersNeedDepth(const FrameRecordParams &p) {
  const auto &bim = p.bim;
  const auto &markers = bim.coordinationMarkers;
  return referenceLitPresentationView(p) && markers.depthTest &&
      ((markers.issueMarkersEnabled && hasDrawCommands(bim.coordinationIssueMarkerDrawCommands)) ||
       (markers.clashMarkersEnabled && markers.clashDepthTest &&
        hasDrawCommands(bim.coordinationClashMarkerDrawCommands)));
}

void recordReferenceBimMarkers(VkCommandBuffer cmd, const FrameRecordParams &p,
                               VkExtent2D extent, const DebugOverlayRenderer *debugOverlay,
                               bool resolvedDepthAvailable) {
  if (!referenceLitPresentationView(p) || !p.pushConstants.wireframe || !debugOverlay)
    return;

  const auto &bim = p.bim;
  const auto &markers = bim.coordinationMarkers;
  const bool issue = markers.issueMarkersEnabled && hasDrawCommands(bim.coordinationIssueMarkerDrawCommands);
  const bool clash = markers.clashMarkersEnabled && hasDrawCommands(bim.coordinationClashMarkerDrawCommands);
  if (!issue && !clash)
    return;

  const auto geometry = overlayGeometry(forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::BimScene),
                                        bim.coordinationMarkerScene);
  if (!geometry.descriptorSet || !geometry.vertexSlice.buffer || !geometry.indexSlice.buffer)
    return;

  auto pushConstants = referenceWireframeConstants(p);
  const auto displayColor = [&](glm::vec3 color) {
    return p.postProcess.encodeSrgbOutput ? glm::convertLinearToSRGB(color) : color;
  };

  // Both markers are triangle wireframes. Use the same sampled-depth route as
  // section grids, then draw X-ray markers with the ordinary display pipeline.
  for (const bool depthTest : {true, false}) {
    const bool drawIssue = issue && markers.depthTest == depthTest;
    const bool drawClash = clash && (markers.depthTest && markers.clashDepthTest) == depthTest;
    if (!drawIssue && !drawClash)
      continue;

    const auto layout = forwardRasterPipelineLayout(p, depthTest
        ? ForwardRasterPipelineLayoutId::BimFloorPlanDisplay : ForwardRasterPipelineLayoutId::Wireframe);
    if (!layout || (depthTest && (!resolvedDepthAvailable ||
        !bindBimPresentationDepth(cmd, p, extent, layout, pushConstants))))
      continue;

    (void)recordBimLightingOverlayFrameCommands(cmd, {
        .framebufferExtent = extent,
        .coordinationIssueMarkers = {.enabled = drawIssue, .depthTest = depthTest,
                                     .color = displayColor(markers.issueColor),
                                     .opacity = markers.issueOpacity, .lineWidth = markers.issueLineWidth},
        .coordinationClashMarkers = {.enabled = drawClash, .depthTest = depthTest,
                                     .color = displayColor(markers.clashColor),
                                     .opacity = markers.clashOpacity, .lineWidth = markers.clashLineWidth},
        .draws = {.coordinationIssueMarkers = bim.coordinationIssueMarkerDrawCommands,
                  .coordinationClashMarkers = bim.coordinationClashMarkerDrawCommands},
        .coordinationMarkerGeometryReady = true,
        .pipelines = {.wireframeDepth = depthTest
            ? forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimSectionDisplayGridDepth) : VK_NULL_HANDLE,
                      .wireframeNoDepth = depthTest ? VK_NULL_HANDLE
            : p.pipelineHandle(RenderTechniqueId::ForwardRaster, kBimDisplayWireframePipeline)},
        .wireframeLayout = layout,
        .coordinationMarkers = geometry,
        .wireframePushConstants = &pushConstants,
        .debugOverlay = debugOverlay,
        .wireframeRasterModeSupported = p.debug.wireframeRasterModeSupported,
        .wireframeWideLinesSupported = p.debug.wireframeWideLinesSupported});
  }
}

bool referenceEditorHighlightsNeedDepth(const FrameRecordParams &p) {
  if (!referenceLitPresentationView(p))
    return false;
  return hasDrawCommands(p.draws.hoveredDrawCommands) ||
         hasDrawCommands(p.bim.draws.hoveredDrawCommands) ||
         std::ranges::any_of(kNativeHighlightRoutes, [&](const auto &route) {
           const auto &draws = p.bim.*route.draws;
           return hasDrawCommands(route.selection ? draws.selectedDrawCommands : draws.hoveredDrawCommands);
         });
}

void recordReferenceEditorHighlights(VkCommandBuffer cmd, const FrameRecordParams &p,
                                     VkExtent2D extent, const DebugOverlayRenderer *debugOverlay,
                                     bool resolvedDepthAvailable) {
  if (!resolvedDepthAvailable || !referenceEditorHighlightsNeedDepth(p) ||
      !p.pushConstants.wireframe || !debugOverlay)
    return;

  const auto layout = forwardRasterPipelineLayout(p, ForwardRasterPipelineLayoutId::BimFloorPlanDisplay);
  auto pushConstants = referenceWireframeConstants(p);
  if (!layout || !bindBimPresentationDepth(cmd, p, extent, layout, pushConstants))
    return;

  const auto &bim = p.bim;
  const auto scene = overlayGeometry(forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::Scene), p.scene);
  const auto bimGeometry = overlayGeometry(forwardRasterDescriptorSet(p, ForwardRasterDescriptorSetId::BimScene),
                                           bim.scene);
  const BimLightingOverlayFrameRecordInputs inputs{
      .bimGeometryReady = bimGeometry.descriptorSet && bimGeometry.vertexSlice.buffer && bimGeometry.indexSlice.buffer,
      .framebufferExtent = extent,
      .draws = {.sceneHover = p.draws.hoveredDrawCommands,
                .bimHover = bim.draws.hoveredDrawCommands,
                .nativePointHover = bim.nativePointDraws.hoveredDrawCommands,
                .nativeCurveHover = bim.nativeCurveDraws.hoveredDrawCommands,
                .nativePointSelection = bim.nativePointDraws.selectedDrawCommands,
                .nativeCurveSelection = bim.nativeCurveDraws.selectedDrawCommands,
                .nativeCurveStrokeHover = bim.nativeCurveStrokeDraws.hoveredDrawCommands,
                .nativeCurveStrokeSelection = bim.nativeCurveStrokeDraws.selectedDrawCommands},
      .nativePointSize = bim.primitivePasses.pointCloud.pointSize,
      .nativeCurveLineWidth = bim.primitivePasses.curves.lineWidth,
      .pipelines = {.wireframeDepth = forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimSectionDisplayGridDepth),
                    .bimPointCloudDepth = forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimPointCloudDisplayDepth),
                    .bimCurveDepth = forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimFloorPlanDisplayDepth),
                    .bimCurveStrokeDepth = forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimSectionDisplayFill)},
      .wireframeLayout = layout,
      .scene = scene,
      .bim = bimGeometry,
      .wireframePushConstants = &pushConstants,
      .debugOverlay = debugOverlay,
      .wireframeRasterModeSupported = p.debug.wireframeRasterModeSupported,
      .wireframeWideLinesSupported = p.debug.wireframeWideLinesSupported,
      .lineListWideLinesSupported = p.debug.lineListWideLinesSupported};
  auto plan = buildBimLightingOverlayFramePlan(inputs);
  if (p.postProcess.encodeSrgbOutput) {
    plan.sceneHover.color = glm::convertLinearToSRGB(plan.sceneHover.color);
    plan.bimHover.color = glm::convertLinearToSRGB(plan.bimHover.color);
    for (const auto &route : kNativeHighlightRoutes) {
      auto &highlight = plan.*route.plan;
      highlight.color = glm::convertLinearToSRGB(highlight.color);
    }
  }
  (void)recordBimLightingOverlayFramePlanCommands(cmd, inputs, plan);
}

void recordBimXrayClashOverlay(VkCommandBuffer cmd, const FrameRecordParams &p,
                               VkExtent2D extent, const DebugOverlayRenderer *debugOverlay) {
  if (!presentsBimXrayClash(p) || !p.pushConstants.wireframe || !debugOverlay)
    return;

  const auto technique = p.runtime.activeTechnique;
  const auto layout = p.pipelineLayout(technique, "wireframe");
  const auto pipeline = p.pipelineHandle(RenderTechniqueId::ForwardRaster, kBimDisplayWireframePipeline);
  const auto descriptor = p.descriptorSet(technique, "bim-scene-descriptor-set");
  const auto geometry = overlayGeometry(descriptor, p.bim.coordinationMarkerScene);
  if (layout == VK_NULL_HANDLE || pipeline == VK_NULL_HANDLE || descriptor == VK_NULL_HANDLE ||
      geometry.vertexSlice.buffer == VK_NULL_HANDLE || geometry.indexSlice.buffer == VK_NULL_HANDLE)
    return;

  const bool overview = p.debug.displayMode == static_cast<uint32_t>(ui::GBufferViewMode::Overview);
  if (overview && !recordOverviewLitTileViewport(cmd, extent))
    return;

  const auto &markers = p.bim.coordinationMarkers;
  WireframePushConstants pushConstants = *p.pushConstants.wireframe;
  pushConstants.viewFlags = kWireframeUnjitteredCamera;
  if (p.pushConstants.bindless) {
    pushConstants.sectionPlaneEnabled = p.pushConstants.bindless->sectionPlaneEnabled;
    pushConstants.sectionPlane = p.pushConstants.bindless->sectionPlane;
  }
  const glm::vec3 color = p.postProcess.encodeSrgbOutput
      ? glm::convertLinearToSRGB(markers.clashColor) : markers.clashColor;
  (void)recordBimLightingOverlayFrameCommands(cmd, {
      .bimGeometryReady = true,
      .framebufferExtent = extent,
      .coordinationClashMarkers = {.enabled = true,
                                   .depthTest = false,
                                   .color = color,
                                   .opacity = markers.clashOpacity,
                                   .lineWidth = overview ? overviewLitTileLineWidth(markers.clashLineWidth)
                                                         : markers.clashLineWidth},
      .draws = {.coordinationClashMarkers = p.bim.coordinationClashMarkerDrawCommands},
      .coordinationMarkerGeometryReady = true,
      .pipelines = {.wireframeNoDepth = pipeline},
      .wireframeLayout = layout,
      .coordinationMarkers = geometry,
      .wireframePushConstants = &pushConstants,
      .debugOverlay = debugOverlay,
      .wireframeRasterModeSupported = p.debug.wireframeRasterModeSupported,
      .wireframeWideLinesSupported = p.debug.wireframeWideLinesSupported});
  if (overview)
    recordSceneViewportAndScissor(cmd, extent);
}

bool presentsBimTechnicalLines(const FrameRecordParams &p) {
  const auto technique = p.runtime.activeTechnique;
  const auto mode = static_cast<ui::GBufferViewMode>(p.debug.displayMode);
  const auto &style = p.bim.technicalElevation;
  return (technique == RenderTechniqueId::ForwardRaster || technique == RenderTechniqueId::DeferredRaster) &&
         (mode == ui::GBufferViewMode::Lit || mode == ui::GBufferViewMode::Overview) &&
         !p.screenshot.sceneLinear && style.enabled && !style.hiddenLineOverlay && !style.depthTestLines &&
         p.pushConstants.wireframe && p.pipelineLayout(technique, "wireframe") != VK_NULL_HANDLE &&
         p.pipelineHandle(RenderTechniqueId::ForwardRaster, kBimDisplayWireframePipeline) != VK_NULL_HANDLE &&
         p.pipelineHandle(RenderTechniqueId::ForwardRaster, kBimDisplayWireframeFrontCullPipeline) != VK_NULL_HANDLE;
}

bool referenceBimTechnicalLinesNeedDepth(const FrameRecordParams &p) {
  const auto &style = p.bim.technicalElevation;
  return referenceLitPresentationView(p) && style.enabled && style.depthTestLines;
}

bool hasMultisampleRasterWireframeOverlayDraws(const FrameRecordParams &p) {
  const auto &technical = p.bim.technicalElevation;
  const auto &wireframe = p.debug.wireframe;
  const bool requested = technical.enabled ? technical.depthTestLines
      : wireframe.enabled && wireframe.mode == DeferredLightingWireframeMode::Overlay;
  if (!requested)
    return false;

  const auto technique = p.runtime.activeTechnique;
  const auto oitSet = p.descriptorSet(technique, "oit-descriptor-set");
  if (!bimMultisampleGatherReady(p, oitSet) || !canSortRasterDisplayOverlays(p, oitSet))
    return false;

  const bool depthTest = technical.enabled ? technical.depthTestLines : wireframe.depthTest;
  const auto [pipeline, frontCull] = rasterWireframeOitPipelines(p, depthTest, true);
  // Both lighting recorders use the ordinary wireframe plan to select cull routes.
  if (!pipeline || !frontCull || !p.pipelineHandle(technique, "wireframe-depth") ||
      (!technical.enabled && !p.pipelineHandle(technique, "wireframe-no-depth")) ||
      !p.pipelineHandle(technique, depthTest ? "wireframe-depth-front-cull" : "wireframe-no-depth-front-cull"))
    return false;

  return hasRasterOverlayDraws(p, hasWireframeTriangleDraws);
}

bool hasMultisampleRasterEditorDiagnosticDraws(const FrameRecordParams &p) {
  const auto technique = p.runtime.activeTechnique;
  const auto &normalValidation = p.debug.normalValidation;
  const auto oitSet = p.descriptorSet(technique, "oit-descriptor-set");
  if ((!p.debug.geometryOverlay && !normalValidation.enabled) || p.debug.fullWireframe() ||
      (technique != RenderTechniqueId::ForwardRaster && technique != RenderTechniqueId::DeferredRaster) ||
      (technique == RenderTechniqueId::ForwardRaster && !p.pushConstants.wireframe) ||
      !canSortRasterDisplayOverlays(p, oitSet))
    return false;

  const auto pipelineReady = [&](const char *name) {
    return p.pipelineHandle(technique, name) != VK_NULL_HANDLE;
  };
  const auto oitLayoutReady = [&](const char *name) {
    return p.pipelineLayout(RenderTechniqueId::ForwardRaster, name) != VK_NULL_HANDLE;
  };
  if (p.debug.geometryOverlay &&
      (!p.pushConstants.bindless || !pipelineReady("geometry-debug") ||
       !pipelineReady(kGeometryDebugOitMsaa) || !oitLayoutReady(kGeometryDebugOit)))
    return false;
  if (normalValidation.enabled &&
      (!p.pushConstants.surfaceNormal || !pipelineReady("normal-validation") ||
       !pipelineReady("surface-normal-line") || !pipelineReady(kSurfaceNormalOitMsaa) ||
       !oitLayoutReady(kSurfaceNormalOit)))
    return false;
  if (normalValidation.enabled && drawsNormalValidationFill(normalValidation)) {
    constexpr std::array facePipelines{
        "normal-validation-front-cull", "normal-validation-no-cull",
        kNormalValidationOitMsaa, kNormalValidationOitMsaaFrontCull, kNormalValidationOitMsaaNoCull,
        kNormalValidationMsaa, kNormalValidationMsaaFrontCull, kNormalValidationMsaaNoCull};
    if (!p.pushConstants.normalValidation ||
        !p.pipelineLayout(technique, "normal-validation") || !oitLayoutReady(kNormalValidationOit) ||
        !std::ranges::all_of(facePipelines, pipelineReady))
      return false;
  }

  return hasRasterOverlayDraws(p, [](const FrameDrawLists &draws) {
    return hasDrawCommands(draws.opaqueDrawCommands) || hasDrawCommands(draws.transparentDrawCommands);
  });
}

void recordRasterEditorDiagnostics(VkCommandBuffer cmd, const FrameRecordParams &p,
                                   const DeferredDebugOverlayRecordInputs &inputs,
                                   VkDescriptorSet oitSet) {
  if (inputs.plan == nullptr ||
      (inputs.plan->geometryOverlaySourceCount == 0u &&
       inputs.plan->normalValidationSourceCount == 0u &&
       inputs.plan->surfaceNormalSourceCount == 0u)) {
    return;
  }

  const bool sort = canSortRasterDisplayOverlays(p, oitSet);
  auto sorted = inputs;
  if (sort) {
    const auto layout = [&p](const char *name) {
      return p.pipelineLayout(RenderTechniqueId::ForwardRaster, name);
    };
    const auto pipeline = [&p](const char *name) {
      return p.pipelineHandle(RenderTechniqueId::ForwardRaster, name);
    };
    sorted.sceneLayout = layout(kGeometryDebugOit);
    sorted.normalValidationLayout = layout(kNormalValidationOit);
    sorted.surfaceNormalLayout = layout(kSurfaceNormalOit);
    sorted.pipelines.geometryDebug = pipeline(kGeometryDebugOit);
    sorted.pipelines.normalValidation = pipeline(kNormalValidationOit);
    sorted.pipelines.normalValidationFrontCull = pipeline(kNormalValidationOitFrontCull);
    sorted.pipelines.normalValidationNoCull = pipeline(kNormalValidationOitNoCull);
    sorted.pipelines.surfaceNormalLine = pipeline(kSurfaceNormalOit);
  }

  const bool sortVertices = sort && sorted.sceneLayout != VK_NULL_HANDLE &&
                            sorted.pipelines.geometryDebug != VK_NULL_HANDLE;
  (void)recordDeferredDebugOverlayGeometryCommands(
      cmd, sortVertices ? sorted : inputs, sortVertices ? oitSet : VK_NULL_HANDLE);

  if (sort && sorted.normalValidationLayout != VK_NULL_HANDLE &&
      sorted.pipelines.normalValidation != VK_NULL_HANDLE &&
      sorted.pipelines.normalValidationFrontCull != VK_NULL_HANDLE &&
      sorted.pipelines.normalValidationNoCull != VK_NULL_HANDLE) {
    // The opaque depth attachment already orders face tint on opaque surfaces.
    // Reserve transparency nodes for tint on transparent surfaces.
    (void)recordDeferredDebugOverlayNormalValidationCommands(
        cmd, inputs, NormalValidationDrawRange::Opaque);
    (void)recordDeferredDebugOverlayNormalValidationCommands(
        cmd, sorted, NormalValidationDrawRange::Transparent, oitSet);
  } else {
    (void)recordDeferredDebugOverlayNormalValidationCommands(cmd, inputs);
  }

  const bool sortNormalLines = sort && sorted.surfaceNormalLayout != VK_NULL_HANDLE &&
                               sorted.pipelines.surfaceNormalLine != VK_NULL_HANDLE;
  (void)recordDeferredDebugOverlaySurfaceNormalCommands(
      cmd, sortNormalLines ? sorted : inputs, sortNormalLines ? oitSet : VK_NULL_HANDLE);
}

void recordMultisampleRasterEditorDiagnostics(
    VkCommandBuffer cmd, const FrameRecordParams &p,
    const DeferredDebugOverlayRecordInputs &inputs, VkDescriptorSet oitSet,
    bool sortOpaqueTint) {
  if (!inputs.plan || !canSortRasterDisplayOverlays(p, oitSet))
    return;

  const auto pipeline = [&p](const char *name) {
    return p.pipelineHandle(p.runtime.activeTechnique, name);
  };
  const auto oitLayout = [&p](const char *name) {
    return p.pipelineLayout(RenderTechniqueId::ForwardRaster, name);
  };
  auto multisample = inputs;
  if (inputs.plan->geometryOverlaySourceCount != 0u) {
    multisample.sceneLayout = oitLayout(kGeometryDebugOit);
    multisample.pipelines.geometryDebug = pipeline(kGeometryDebugOitMsaa);
    (void)recordDeferredDebugOverlayGeometryCommands(cmd, multisample, oitSet);
  }
  if (inputs.plan->normalValidationSourceCount != 0u && drawsNormalValidationFill(inputs.normalValidationSettings)) {
    // Opaque face tint blends into the lighting attachment without allocating
    // an OIT node for every covered sample of the selected face.
    if (!sortOpaqueTint) {
      multisample.pipelines.normalValidation = pipeline(kNormalValidationMsaa);
      multisample.pipelines.normalValidationFrontCull = pipeline(kNormalValidationMsaaFrontCull);
      multisample.pipelines.normalValidationNoCull = pipeline(kNormalValidationMsaaNoCull);
      (void)recordDeferredDebugOverlayNormalValidationCommands(
          cmd, multisample, NormalValidationDrawRange::Opaque);
    }

    multisample.normalValidationLayout = oitLayout(kNormalValidationOit);
    multisample.pipelines.normalValidation = pipeline(kNormalValidationOitMsaa);
    multisample.pipelines.normalValidationFrontCull = pipeline(kNormalValidationOitMsaaFrontCull);
    multisample.pipelines.normalValidationNoCull = pipeline(kNormalValidationOitMsaaNoCull);
    if (sortOpaqueTint) {
      (void)recordDeferredDebugOverlayNormalValidationCommands(
          cmd, multisample, NormalValidationDrawRange::Opaque, oitSet);
    }
    (void)recordDeferredDebugOverlayNormalValidationCommands(
        cmd, multisample, NormalValidationDrawRange::Transparent, oitSet);
  }
  if (inputs.plan->surfaceNormalSourceCount != 0u) {
    multisample.surfaceNormalLayout = oitLayout(kSurfaceNormalOit);
    multisample.pipelines.surfaceNormalLine = pipeline(kSurfaceNormalOitMsaa);
    (void)recordDeferredDebugOverlaySurfaceNormalCommands(cmd, multisample, oitSet);
  }
}

bool recordWireframeOitOverlay(
    VkCommandBuffer cmd, const FrameRecordParams &p,
    const DeferredDebugOverlayRecordInputs &inputs, bool depthTest,
    VkDescriptorSet oitSet, bool multisample) {
  if (!canSortRasterDisplayOverlays(p, oitSet)) {
    return false;
  }

  auto sorted = inputs;
  sorted.wireframeLayout = p.pipelineLayout(RenderTechniqueId::ForwardRaster, kBimNativeOitLayout);
  const auto [pipeline, frontCull] = rasterWireframeOitPipelines(p, depthTest, multisample);
  if (sorted.wireframeLayout == VK_NULL_HANDLE || pipeline == VK_NULL_HANDLE || frontCull == VK_NULL_HANDLE) {
    return false;
  }
  if (depthTest) {
    sorted.pipelines.wireframeDepth = pipeline;
    sorted.pipelines.wireframeDepthFrontCull = frontCull;
  } else {
    sorted.pipelines.wireframeNoDepth = pipeline;
    sorted.pipelines.wireframeNoDepthFrontCull = frontCull;
  }
  return recordDeferredDebugOverlayWireframeOverlayCommands(cmd, sorted, oitSet);
}

void recordBimTechnicalPresentationLines(VkCommandBuffer cmd, const FrameRecordParams &p,
                                        VkExtent2D extent, const DebugOverlayRenderer *debugOverlay,
                                        bool resolvedDepthAvailable) {
  const auto &style = p.bim.technicalElevation;
  const bool reference = referenceLitPresentationView(p);
  if (!debugOverlay || !p.pushConstants.wireframe ||
      !(reference ? style.enabled : presentsBimTechnicalLines(p)))
    return;

  const bool depthTest = style.depthTestLines;
  const auto technique = reference ? RenderTechniqueId::ForwardRaster : p.runtime.activeTechnique;
  const auto layout = depthTest ? forwardRasterPipelineLayout(p, ForwardRasterPipelineLayoutId::BimFloorPlanDisplay)
                                : p.pipelineLayout(technique, "wireframe");
  if (!layout || (depthTest && !resolvedDepthAvailable))
    return;

  DeferredDebugOverlayPipelineHandles pipelines{};
  if (depthTest) {
    pipelines.wireframeDepth = forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimSectionDisplayGridDepth);
    pipelines.wireframeDepthFrontCull =
        forwardRasterPipelineHandle(p, ForwardRasterPipelineId::BimTechnicalDisplayDepthFrontCull);
  } else {
    pipelines.wireframeNoDepth = p.pipelineHandle(RenderTechniqueId::ForwardRaster, kBimDisplayWireframePipeline);
    pipelines.wireframeNoDepthFrontCull =
        p.pipelineHandle(RenderTechniqueId::ForwardRaster, kBimDisplayWireframeFrontCullPipeline);
  }
  const auto lighting = buildDeferredLightingFrameState({
      .wireframeSupported = true,
      .bimTechnicalElevation = {.enabled = style.enabled, .hiddenLineOverlay = style.hiddenLineOverlay,
                                .depthTestLines = depthTest, .lineColor = style.lineColor,
                                .lineWidth = style.lineWidth, .overlayIntensity = style.overlayIntensity},
      .pipelines = {.wireframeDepth = pipelines.wireframeDepth != VK_NULL_HANDLE,
                    .wireframeNoDepth = pipelines.wireframeNoDepth != VK_NULL_HANDLE}});
  if (!lighting.bimTechnicalElevationEnabled)
    return;

  auto pushConstants = *p.pushConstants.wireframe;
  pushConstants.viewFlags = kWireframeUnjitteredCamera;
  if (reference)
    pushConstants.useObjectColor = 0u;
  if (p.pushConstants.bindless) {
    pushConstants.sectionPlaneEnabled = p.pushConstants.bindless->sectionPlaneEnabled;
    pushConstants.sectionPlane = p.pushConstants.bindless->sectionPlane;
  }
  if (depthTest && !bindBimPresentationDepth(cmd, p, extent, layout, pushConstants))
    return;

  const auto sceneSet = p.descriptorSet(technique, "scene-descriptor-set");
  const auto bimSet = p.descriptorSet(technique, "bim-scene-descriptor-set");
  const bool sceneReady = sceneSet && p.scene.vertexSlice.buffer && p.scene.indexSlice.buffer;
  const bool bimReady = bimSet && p.bim.scene.vertexSlice.buffer && p.bim.scene.indexSlice.buffer;
  const bool overview = p.debug.displayMode == static_cast<uint32_t>(ui::GBufferViewMode::Overview);
  const float width = overview ? overviewLitTileLineWidth(lighting.wireframeSettings.lineWidth)
                               : lighting.wireframeSettings.lineWidth;
  const auto plan = buildDeferredDebugOverlayPlan({
      .frameState = {.wireframeOverlayMode = true, .wireframeDepthTest = depthTest, .wireframeLineWidth = width},
      .pipelines = {.wireframeDepth = pipelines.wireframeDepth != VK_NULL_HANDLE,
                    .wireframeNoDepth = pipelines.wireframeNoDepth != VK_NULL_HANDLE,
                    .wireframeDepthFrontCull = pipelines.wireframeDepthFrontCull != VK_NULL_HANDLE,
                    .wireframeNoDepthFrontCull = pipelines.wireframeNoDepthFrontCull != VK_NULL_HANDLE},
      .wireframePushConstantsReady = true,
      .sources = {{{.source = DeferredDebugOverlaySource::Scene, .geometryReady = sceneReady,
                     .draws = debugOverlayDrawLists(p.draws)},
                    {.source = DeferredDebugOverlaySource::BimMesh, .geometryReady = bimReady,
                     .draws = debugOverlayDrawLists(p.bim.draws)},
                    {.source = DeferredDebugOverlaySource::BimPointPlaceholders, .geometryReady = bimReady,
                     .draws = debugOverlayDrawLists(p.bim.pointDraws)},
                    {.source = DeferredDebugOverlaySource::BimCurvePlaceholders, .geometryReady = bimReady,
                     .draws = debugOverlayDrawLists(p.bim.curveDraws)}}},
      .sourceCount = kDeferredDebugOverlaySourceCapacity});
  if (plan.wireframeOverlaySourceCount == 0 || (overview && !recordOverviewLitTileViewport(cmd, extent)))
    return;

  const auto &color = lighting.wireframeSettings.color;
  (void)recordDeferredDebugOverlayWireframeOverlayCommands(cmd, {
      .plan = &plan, .pipelines = pipelines, .wireframeLayout = layout,
      .scene = {.descriptorSet = sceneSet, .vertexSlice = p.scene.vertexSlice,
                .indexSlice = p.scene.indexSlice, .indexType = p.scene.indexType},
      .bim = {.descriptorSet = bimSet, .vertexSlice = p.bim.scene.vertexSlice,
              .indexSlice = p.bim.scene.indexSlice, .indexType = p.bim.scene.indexType},
      .wireframePushConstants = &pushConstants,
      .wireframeColor = p.postProcess.encodeSrgbOutput ? glm::convertLinearToSRGB(color) : color,
      .wireframeIntensity = lighting.wireframeIntensity, .wireframeLineWidth = width,
      .wireframeRasterModeSupported = p.debug.wireframeRasterModeSupported,
      .wireframeWideLinesSupported = p.debug.wireframeWideLinesSupported, .debugOverlay = debugOverlay});
  if (overview)
    recordSceneViewportAndScissor(cmd, extent);
}

bool recordBimSelectionStrokeMask(VkCommandBuffer cmd, const FrameRecordParams &p,
                                  VkExtent2D extent, const DebugOverlayRenderer *debugOverlay) {
  if (cmd == VK_NULL_HANDLE || !debugOverlay || !meshSelectionPresentationReady(p))
    return false;

  const bool primarySelected = hasSelectedMeshGeometry(p, false) &&
      (isReferenceRayTechnique(p.runtime.activeTechnique) || usesMultisampleOit(p));
  const bool bimSelected = hasSelectedMeshGeometry(p, true);
  if (!primarySelected && !bimSelected)
    return false;

  const auto technique = meshSelectionResourceTechnique(p);
  const auto layout = p.pipelineLayout(technique, "wireframe");
  const auto clearSilhouette = p.pipelineHandle(RenderTechniqueId::ForwardRaster, kBimSelectionClearSilhouettePipeline);
  const auto expandSilhouette = p.pipelineHandle(RenderTechniqueId::ForwardRaster, kBimSelectionExpandSilhouettePipeline);
  const auto *mask = p.imageBinding(RenderTechniqueId::ForwardRaster, kBimSelectionStrokeImage);
  if (mask->extent.width != extent.width || mask->extent.height != extent.height)
    return false;

  struct SelectionSource {
    const std::vector<DrawCommand> *draws;
    BimLightingOverlayGeometryBinding geometry;
  };
  const std::array sources{
      SelectionSource{primarySelected ? p.draws.selectedDrawCommands : nullptr,
                      overlayGeometry(p.descriptorSet(technique, "scene-descriptor-set"), p.scene)},
      SelectionSource{bimSelected ? p.bim.draws.selectedDrawCommands : nullptr,
                      overlayGeometry(p.descriptorSet(technique, "bim-scene-descriptor-set"), p.bim.scene)}};

  const bool overview = p.debug.displayMode == static_cast<uint32_t>(ui::GBufferViewMode::Overview);
  if (overview) {
    if (!recordOverviewLitTileViewport(cmd, extent))
      return false;
  } else {
    recordSceneViewportAndScissor(cmd, extent);
  }

  // The previous use of this swapchain image's mask is retired with the frame.
  VkImageMemoryBarrier2 barrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
      .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
      .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
      .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
      .image = mask->image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
  const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
      .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &barrier};
  vkCmdPipelineBarrier2(cmd, &dependency);

  const VkRenderingAttachmentInfo attachment{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO,
      .imageView = mask->view, .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
      .loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
  const VkRenderingInfo rendering{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO,
      .renderArea = {{0, 0}, extent}, .layerCount = 1,
      .colorAttachmentCount = 1, .pColorAttachments = &attachment};
  vkCmdBeginRendering(cmd, &rendering);
  WireframePushConstants pushConstants = *p.pushConstants.wireframe;
  pushConstants.viewFlags = kWireframeUnjitteredCamera;
  pushConstants.useObjectColor = 0u;
  if (p.pushConstants.bindless) {
    pushConstants.sectionPlaneEnabled = p.pushConstants.bindless->sectionPlaneEnabled;
    pushConstants.sectionPlane = p.pushConstants.bindless->sectionPlane;
  }
  // Use the full display extent so Overview scales the stroke with the scene tile.
  pushConstants.padding7 = static_cast<float>(extent.width);
  pushConstants.padding8 = static_cast<float>(extent.height);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, expandSilhouette);
  for (const auto &source : sources) {
    if (source.draws && bindGeometryIfReady(cmd, source.geometry, layout))
      debugOverlay->drawSelectionStroke(cmd, layout, *source.draws, glm::vec3(1.0f), pushConstants);
  }
  // Erase the entire original union after all expanded triangles are drawn.
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, clearSilhouette);
  for (const auto &source : sources) {
    if (source.draws && bindGeometryIfReady(cmd, source.geometry, layout))
      debugOverlay->drawWireframe(cmd, layout, *source.draws, glm::vec3(0.0f), 1.0f, 1.0f, pushConstants);
  }
  vkCmdEndRendering(cmd);

  barrier.srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
  barrier.srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
  barrier.dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
  barrier.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
  barrier.oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
  barrier.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
  vkCmdPipelineBarrier2(cmd, &dependency);
  return true;
}

void recordBimSelectionDisplay(VkCommandBuffer cmd, const FrameRecordParams &p,
                               VkDescriptorSet postProcessSet) {
  const auto pipeline = p.pipelineHandle(RenderTechniqueId::ForwardRaster, kBimSelectionDisplayPipeline);
  const auto layout = p.pipelineLayout(meshSelectionResourceTechnique(p), "post-process");
  if (!pipeline || !layout || !postProcessSet)
    return;
  const glm::vec4 color(p.postProcess.encodeSrgbOutput ? glm::convertLinearToSRGB(kSelectionColor) : kSelectionColor, 1.0f);
  vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
  vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &postProcessSet, 0, nullptr);
  vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(color), &color);
  vkCmdDraw(cmd, 3, 1, 0, 0);
}

} // namespace container::renderer
