#pragma once

#include "Container/renderer/core/FrameRecorder.h"

#include <string_view>

namespace container::renderer {

enum class ForwardRasterPipelineId {
  DepthPrepass,
  DepthPrepassFrontCull,
  DepthPrepassNoCull,
  BimDepthPrepass,
  BimDepthPrepassFrontCull,
  BimDepthPrepassNoCull,
  ForwardOpaque,
  ForwardOpaqueFrontCull,
  ForwardOpaqueNoCull,
  ForwardOpaqueRay,
  ForwardOpaqueRayFrontCull,
  ForwardOpaqueRayNoCull,
  ForwardOpaqueSsr,
  ForwardOpaqueSsrFrontCull,
  ForwardOpaqueSsrNoCull,
  ForwardOpaqueSsrRay,
  ForwardOpaqueSsrRayFrontCull,
  ForwardOpaqueSsrRayNoCull,
  Sky,
  SkySsr,
  Transparent,
  TransparentFrontCull,
  TransparentNoCull,
  TransparentMsaa,
  TransparentMsaaFrontCull,
  TransparentMsaaNoCull,
  BimPointCloudDepth,
  BimPointCloudNoDepth,
  BimCurveDepth,
  BimCurveNoDepth,
  BimCurveStrokeDepth,
  BimCurveStrokeNoDepth,
  GeometryDebug,
  NormalValidation,
  NormalValidationFrontCull,
  NormalValidationNoCull,
  SurfaceNormalLine,
  WireframeDepth,
  WireframeNoDepth,
  WireframeDepthFrontCull,
  WireframeNoDepthFrontCull,
  BimFloorPlanDepth,
  BimFloorPlanNoDepth,
  BimSectionClipCapFill,
  BimSectionClipCapHatch,
  BimFloorPlanDisplayDepth,
  BimFloorPlanDisplayNoDepth,
  BimPointCloudDisplayDepth,
  BimSectionDisplayFill,
  BimSectionDisplayGridDepth,
  BimTechnicalDisplayDepthFrontCull,
  SelectionMask,
  SelectionOutline,
  PostProcess,
  LightGizmo,
  LightGizmoCoverage,
  TransformGizmo,
  TransformGizmoSolid,
  TransformGizmoOverlay,
  TransformGizmoSolidOverlay,
};

[[nodiscard]] inline std::string_view
forwardRasterPipelineName(ForwardRasterPipelineId id) {
  switch (id) {
  case ForwardRasterPipelineId::DepthPrepass:
    return "depth-prepass";
  case ForwardRasterPipelineId::DepthPrepassFrontCull:
    return "depth-prepass-front-cull";
  case ForwardRasterPipelineId::DepthPrepassNoCull:
    return "depth-prepass-no-cull";
  case ForwardRasterPipelineId::BimDepthPrepass:
    return "bim-depth-prepass";
  case ForwardRasterPipelineId::BimDepthPrepassFrontCull:
    return "bim-depth-prepass-front-cull";
  case ForwardRasterPipelineId::BimDepthPrepassNoCull:
    return "bim-depth-prepass-no-cull";
  case ForwardRasterPipelineId::ForwardOpaque:
    return "forward-opaque";
  case ForwardRasterPipelineId::ForwardOpaqueFrontCull:
    return "forward-opaque-front-cull";
  case ForwardRasterPipelineId::ForwardOpaqueNoCull:
    return "forward-opaque-no-cull";
  case ForwardRasterPipelineId::ForwardOpaqueRay:
    return "forward-opaque-ray";
  case ForwardRasterPipelineId::ForwardOpaqueRayFrontCull:
    return "forward-opaque-ray-front-cull";
  case ForwardRasterPipelineId::ForwardOpaqueRayNoCull:
    return "forward-opaque-ray-no-cull";
  case ForwardRasterPipelineId::ForwardOpaqueSsr:
    return "forward-opaque-ssr";
  case ForwardRasterPipelineId::ForwardOpaqueSsrFrontCull:
    return "forward-opaque-ssr-front-cull";
  case ForwardRasterPipelineId::ForwardOpaqueSsrNoCull:
    return "forward-opaque-ssr-no-cull";
  case ForwardRasterPipelineId::ForwardOpaqueSsrRay:
    return "forward-opaque-ssr-ray";
  case ForwardRasterPipelineId::ForwardOpaqueSsrRayFrontCull:
    return "forward-opaque-ssr-ray-front-cull";
  case ForwardRasterPipelineId::ForwardOpaqueSsrRayNoCull:
    return "forward-opaque-ssr-ray-no-cull";
  case ForwardRasterPipelineId::Sky:
    return "forward-sky";
  case ForwardRasterPipelineId::SkySsr:
    return "forward-sky-ssr";
  case ForwardRasterPipelineId::Transparent:
    return "forward-transparent";
  case ForwardRasterPipelineId::TransparentFrontCull:
    return "forward-transparent-front-cull";
  case ForwardRasterPipelineId::TransparentNoCull:
    return "forward-transparent-no-cull";
  case ForwardRasterPipelineId::TransparentMsaa:
    return "transparent-msaa";
  case ForwardRasterPipelineId::TransparentMsaaFrontCull:
    return "transparent-msaa-front-cull";
  case ForwardRasterPipelineId::TransparentMsaaNoCull:
    return "transparent-msaa-no-cull";
  case ForwardRasterPipelineId::BimPointCloudDepth:
    return "bim-point-cloud-depth";
  case ForwardRasterPipelineId::BimPointCloudNoDepth:
    return "bim-point-cloud-no-depth";
  case ForwardRasterPipelineId::BimCurveDepth:
    return "bim-curve-depth";
  case ForwardRasterPipelineId::BimCurveNoDepth:
    return "bim-curve-no-depth";
  case ForwardRasterPipelineId::BimCurveStrokeDepth:
    return "bim-curve-stroke-depth";
  case ForwardRasterPipelineId::BimCurveStrokeNoDepth:
    return "bim-curve-stroke-no-depth";
  case ForwardRasterPipelineId::GeometryDebug:
    return "geometry-debug";
  case ForwardRasterPipelineId::NormalValidation:
    return "normal-validation";
  case ForwardRasterPipelineId::NormalValidationFrontCull:
    return "normal-validation-front-cull";
  case ForwardRasterPipelineId::NormalValidationNoCull:
    return "normal-validation-no-cull";
  case ForwardRasterPipelineId::SurfaceNormalLine:
    return "surface-normal-line";
  case ForwardRasterPipelineId::WireframeDepth:
    return "wireframe-depth";
  case ForwardRasterPipelineId::WireframeNoDepth:
    return "wireframe-no-depth";
  case ForwardRasterPipelineId::WireframeDepthFrontCull:
    return "wireframe-depth-front-cull";
  case ForwardRasterPipelineId::WireframeNoDepthFrontCull:
    return "wireframe-no-depth-front-cull";
  case ForwardRasterPipelineId::BimFloorPlanDepth:
    return "bim-floor-plan-depth";
  case ForwardRasterPipelineId::BimFloorPlanNoDepth:
    return "bim-floor-plan-no-depth";
  case ForwardRasterPipelineId::BimSectionClipCapFill:
    return "bim-section-clip-cap-fill";
  case ForwardRasterPipelineId::BimSectionClipCapHatch:
    return "bim-section-clip-cap-hatch";
  case ForwardRasterPipelineId::BimFloorPlanDisplayDepth:
    return "bim-floor-plan-display-depth";
  case ForwardRasterPipelineId::BimFloorPlanDisplayNoDepth:
    return "bim-floor-plan-display-no-depth";
  case ForwardRasterPipelineId::BimPointCloudDisplayDepth:
    return "bim-point-cloud-display-depth";
  case ForwardRasterPipelineId::BimSectionDisplayFill:
    return "bim-section-display-fill";
  case ForwardRasterPipelineId::BimSectionDisplayGridDepth:
    return "bim-section-display-grid-depth";
  case ForwardRasterPipelineId::BimTechnicalDisplayDepthFrontCull:
    return "bim-technical-display-depth-front-cull";
  case ForwardRasterPipelineId::SelectionMask:
    return "selection-mask";
  case ForwardRasterPipelineId::SelectionOutline:
    return "selection-outline";
  case ForwardRasterPipelineId::PostProcess:
    return "post-process";
  case ForwardRasterPipelineId::LightGizmo:
    return "light-gizmo";
  case ForwardRasterPipelineId::LightGizmoCoverage:
    return "light-gizmo-coverage";
  case ForwardRasterPipelineId::TransformGizmo:
    return "transform-gizmo";
  case ForwardRasterPipelineId::TransformGizmoSolid:
    return "transform-gizmo-solid";
  case ForwardRasterPipelineId::TransformGizmoOverlay:
    return "transform-gizmo-overlay";
  case ForwardRasterPipelineId::TransformGizmoSolidOverlay:
    return "transform-gizmo-solid-overlay";
  }
  return {};
}

enum class ForwardRasterPipelineLayoutId {
  Scene,
  Transparent,
  ForwardRay,
  PostProcess,
  LightGizmo,
  TransformGizmo,
  Wireframe,
  NormalValidation,
  SurfaceNormal,
  BimFloorPlanDisplay,
};

[[nodiscard]] inline std::string_view
forwardRasterPipelineLayoutName(ForwardRasterPipelineLayoutId id) {
  switch (id) {
  case ForwardRasterPipelineLayoutId::Scene:
    return "scene";
  case ForwardRasterPipelineLayoutId::Transparent:
    return "transparent";
  case ForwardRasterPipelineLayoutId::ForwardRay:
    return "forward-ray";
  case ForwardRasterPipelineLayoutId::PostProcess:
    return "post-process";
  case ForwardRasterPipelineLayoutId::LightGizmo:
    return "light-gizmo";
  case ForwardRasterPipelineLayoutId::TransformGizmo:
    return "transform-gizmo";
  case ForwardRasterPipelineLayoutId::Wireframe:
    return "wireframe";
  case ForwardRasterPipelineLayoutId::NormalValidation:
    return "normal-validation";
  case ForwardRasterPipelineLayoutId::SurfaceNormal:
    return "surface-normal";
  case ForwardRasterPipelineLayoutId::BimFloorPlanDisplay:
    return "bim-floor-plan-display";
  }
  return {};
}

[[nodiscard]] inline VkPipeline
forwardRasterPipelineHandle(const FrameRecordParams &p,
                            ForwardRasterPipelineId id) {
  return p.pipelineHandle(RenderTechniqueId::ForwardRaster,
                          forwardRasterPipelineName(id));
}

[[nodiscard]] inline bool
forwardRasterPipelineReady(const FrameRecordParams &p,
                           ForwardRasterPipelineId id) {
  return forwardRasterPipelineHandle(p, id) != VK_NULL_HANDLE;
}

[[nodiscard]] inline VkPipelineLayout
forwardRasterPipelineLayout(const FrameRecordParams &p,
                            ForwardRasterPipelineLayoutId id) {
  return p.pipelineLayout(RenderTechniqueId::ForwardRaster,
                          forwardRasterPipelineLayoutName(id));
}

[[nodiscard]] inline bool
forwardRasterPipelineLayoutReady(const FrameRecordParams &p,
                                 ForwardRasterPipelineLayoutId id) {
  return forwardRasterPipelineLayout(p, id) != VK_NULL_HANDLE;
}

} // namespace container::renderer
