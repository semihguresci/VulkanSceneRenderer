#pragma once

#include "Container/common/CommonVulkan.h"
#include "Container/renderer/debug/DebugOverlayRenderer.h"
#include "Container/renderer/deferred/DeferredRasterDebugOverlayPlanner.h"
#include "Container/utility/SceneData.h"
#include "Container/utility/VulkanMemoryManager.h"

namespace container::renderer {

inline constexpr char kGeometryDebugOit[] = "geometry-debug-oit";
inline constexpr char kNormalValidationOit[] = "normal-validation-oit";
inline constexpr char kNormalValidationOitFrontCull[] = "normal-validation-oit-front-cull";
inline constexpr char kNormalValidationOitNoCull[] = "normal-validation-oit-no-cull";
inline constexpr char kSurfaceNormalOit[] = "surface-normal-oit";
inline constexpr char kGeometryDebugOitMsaa[] = "geometry-debug-oit-msaa";
inline constexpr char kNormalValidationOitMsaa[] = "normal-validation-oit-msaa";
inline constexpr char kNormalValidationOitMsaaFrontCull[] = "normal-validation-oit-msaa-front-cull";
inline constexpr char kNormalValidationOitMsaaNoCull[] = "normal-validation-oit-msaa-no-cull";
inline constexpr char kSurfaceNormalOitMsaa[] = "surface-normal-oit-msaa";
inline constexpr char kNormalValidationMsaa[] = "normal-validation-msaa";
inline constexpr char kNormalValidationMsaaFrontCull[] = "normal-validation-msaa-front-cull";
inline constexpr char kNormalValidationMsaaNoCull[] = "normal-validation-msaa-no-cull";

struct DeferredDebugOverlayGeometryBinding {
  VkDescriptorSet descriptorSet{VK_NULL_HANDLE};
  container::gpu::BufferSlice vertexSlice{};
  container::gpu::BufferSlice indexSlice{};
  VkIndexType indexType{VK_INDEX_TYPE_UINT32};
};

struct DeferredDebugOverlayDiagnosticGeometry {
  container::gpu::BufferSlice vertexSlice{};
  container::gpu::BufferSlice indexSlice{};
  uint32_t indexCount{0};
};

struct DeferredDebugOverlayPipelineHandles {
  VkPipeline wireframeDepth{VK_NULL_HANDLE};
  VkPipeline wireframeNoDepth{VK_NULL_HANDLE};
  VkPipeline wireframeDepthFrontCull{VK_NULL_HANDLE};
  VkPipeline wireframeNoDepthFrontCull{VK_NULL_HANDLE};
  VkPipeline objectNormalDebug{VK_NULL_HANDLE};
  VkPipeline objectNormalDebugFrontCull{VK_NULL_HANDLE};
  VkPipeline objectNormalDebugNoCull{VK_NULL_HANDLE};
  VkPipeline geometryDebug{VK_NULL_HANDLE};
  VkPipeline normalValidation{VK_NULL_HANDLE};
  VkPipeline normalValidationFrontCull{VK_NULL_HANDLE};
  VkPipeline normalValidationNoCull{VK_NULL_HANDLE};
  VkPipeline surfaceNormalLine{VK_NULL_HANDLE};
};

struct DeferredDebugOverlayRecordInputs {
  const DeferredDebugOverlayPlan *plan{nullptr};
  DeferredDebugOverlayPipelineHandles pipelines{};
  VkPipelineLayout sceneLayout{VK_NULL_HANDLE};
  VkPipelineLayout wireframeLayout{VK_NULL_HANDLE};
  VkPipelineLayout normalValidationLayout{VK_NULL_HANDLE};
  VkPipelineLayout surfaceNormalLayout{VK_NULL_HANDLE};
  DeferredDebugOverlayGeometryBinding scene{};
  DeferredDebugOverlayGeometryBinding bim{};
  DeferredDebugOverlayDiagnosticGeometry diagnostic{};
  const container::gpu::BindlessPushConstants *bindlessPushConstants{nullptr};
  const WireframePushConstants *wireframePushConstants{nullptr};
  const NormalValidationPushConstants *normalValidationPushConstants{nullptr};
  const SurfaceNormalPushConstants *surfaceNormalPushConstants{nullptr};
  container::gpu::NormalValidationSettings normalValidationSettings{};
  glm::vec3 wireframeColor{0.0f, 1.0f, 0.0f};
  float wireframeIntensity{1.0f};
  float wireframeLineWidth{1.0f};
  bool wireframeRasterModeSupported{false};
  bool wireframeWideLinesSupported{false};
  const DebugOverlayRenderer *debugOverlay{nullptr};
};

[[nodiscard]] bool recordDeferredDebugOverlayWireframeFullCommands(
    VkCommandBuffer cmd, const DeferredDebugOverlayRecordInputs &inputs);

[[nodiscard]] bool recordDeferredDebugOverlayObjectNormalCommands(
    VkCommandBuffer cmd, const DeferredDebugOverlayRecordInputs &inputs);

[[nodiscard]] bool recordDeferredDebugOverlayGeometryCommands(
    VkCommandBuffer cmd, const DeferredDebugOverlayRecordInputs &inputs,
    VkDescriptorSet oitSet = VK_NULL_HANDLE);

enum class NormalValidationDrawRange { All, Opaque, Transparent };
[[nodiscard]] bool recordDeferredDebugOverlayNormalValidationCommands(
    VkCommandBuffer cmd, const DeferredDebugOverlayRecordInputs &inputs,
    NormalValidationDrawRange range = NormalValidationDrawRange::All,
    VkDescriptorSet oitSet = VK_NULL_HANDLE);

[[nodiscard]] bool recordDeferredDebugOverlaySurfaceNormalCommands(
    VkCommandBuffer cmd, const DeferredDebugOverlayRecordInputs &inputs,
    VkDescriptorSet oitSet = VK_NULL_HANDLE);

[[nodiscard]] bool recordDeferredDebugOverlayWireframeOverlayCommands(
    VkCommandBuffer cmd, const DeferredDebugOverlayRecordInputs &inputs,
    VkDescriptorSet oitSet = VK_NULL_HANDLE);

} // namespace container::renderer
