#pragma once

#include "Container/renderer/core/RenderDisplay.h"
#include "Container/common/CommonVulkan.h"
#include "Container/renderer/debug/DebugOverlayRenderer.h"
#include "Container/renderer/scene/TransformGizmoState.h"

#include <cstdint>

namespace container::renderer {

struct DeferredTransformGizmoDrawInputs {
  VkCommandBuffer commandBuffer{VK_NULL_HANDLE};
  VkExtent2D extent{};
  FrameTransformGizmoState gizmo{};
  bool wideLinesSupported{false};
  VkDescriptorSet lightingDescriptorSet{VK_NULL_HANDLE};
  VkPipelineLayout pipelineLayout{VK_NULL_HANDLE};
  VkPipeline pipeline{VK_NULL_HANDLE};
  VkPipeline solidPipeline{VK_NULL_HANDLE};
  TransformGizmoPushConstants* pushConstants{nullptr};
};

struct DeferredTransformGizmoPassInputs {
  RenderingPassHandle renderPass{VK_NULL_HANDLE};
  RenderingTargetHandle framebuffer{VK_NULL_HANDLE};
  DeferredTransformGizmoDrawInputs draw{};
};

[[nodiscard]] uint32_t deferredTransformGizmoVertexCount(
    ViewportTool tool);
[[nodiscard]] bool deferredTransformGizmoUsesSolidArrowheads(
    ViewportTool tool);

void updateDeferredTransformGizmoPushConstants(
    TransformGizmoPushConstants& pushConstants,
    const FrameTransformGizmoState& gizmo);

void recordDeferredTransformGizmoPass(
    const DeferredTransformGizmoPassInputs& inputs);
void recordDeferredTransformGizmoOverlay(
    const DeferredTransformGizmoDrawInputs& inputs);

}  // namespace container::renderer
