#pragma once

#include "Container/renderer/effects/GaussianSplatPass.h"
#include "Container/renderer/effects/RadianceFieldPass.h"

#include "Container/renderer/effects/ScreenReflectionSettings.h"
#include "Container/renderer/effects/VolumetricFogSettings.h"

#include "Container/renderer/effects/DisplayGrade.h"

#include "Container/common/CommonVulkan.h"
#include "Container/renderer/bim/BimServiceRouteDrawData.h"
#include "Container/renderer/bim/BimSunHoursOverlay.h"
#include "Container/renderer/core/RenderExtraction.h"
#include "Container/renderer/core/RenderGraph.h"
#include "Container/renderer/core/RenderTechnique.h"
#include "Container/renderer/debug/DebugOverlayPushConstants.h"
#include "Container/renderer/deferred/DeferredRasterLighting.h"
#include "Container/renderer/scene/DrawCommand.h"
#include "Container/renderer/scene/SceneDiagnosticCubeRecorder.h"
#include "Container/renderer/scene/TransformGizmoState.h"
#include "Container/utility/SceneData.h"
#include "Container/utility/VulkanMemoryManager.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>
#include <vector>

// Forward declarations — full headers only needed in FrameRecorder.cpp.
namespace container::renderer {
class BloomManager;
class OpenVdbVolumeRenderer;
class TemporalManager;
enum class FsrFrameStage : uint8_t;
class PbrAuxiliaryPass;
class ScreenReflectionPass;
class VolumetricFogPass;
class LightingManager;
class RayShadowManager;
class DdgiManager;
class BimManager;
class GpuCullManager;
class FrameResourceRegistry;
class PipelineRegistry;
class RenderPassGpuProfiler;
class RendererTelemetry;
class ShadowCullManager;
class ShadowManager;
struct FrameBufferBinding;
struct FrameDescriptorBinding;
struct FrameFramebufferBinding;
struct FrameImageBinding;
struct BimSectionCapDrawStyle;
struct BimSectionMarkerLine;
struct FrameResourceBinding;
struct FrameSamplerBinding;
struct LightPushConstants;
} // namespace container::renderer

namespace container::renderer {

struct FrameRecordParams;

struct FrameRecordLifecycleHooks {
  std::function<void(const FrameRecordParams &)> beforePrepareFrame{};
  std::function<void(const FrameRecordParams &, const RenderGraph &)>
      afterPrepareFrame{};
  std::function<void(VkCommandBuffer, const FrameRecordParams &)>
      afterCommandBufferBegin{};
  std::function<void(VkCommandBuffer, const FrameRecordParams &)>
      afterGraphExecution{};
};

struct FrameRuntimeResources {
  struct SceneRefraction {
    VkImage colorSnapshot{VK_NULL_HANDLE};
    VkBuffer availability{VK_NULL_HANDLE};
  } sceneRefraction{};
  uint32_t frameSlot{0};
  uint32_t imageIndex{0};
  RenderTechniqueId activeTechnique{RenderTechniqueId::DeferredRaster};
  VkExtent2D sceneExtent{};
};

struct FrameSceneGeometry {
  container::gpu::BufferSlice vertexSlice{};
  container::gpu::BufferSlice indexSlice{};
  VkIndexType indexType{VK_INDEX_TYPE_UINT32};
  const std::vector<container::gpu::ObjectData> *objectData{nullptr};
  uint64_t objectDataRevision{0};
  VkBuffer objectBuffer{VK_NULL_HANDLE};
  VkDeviceSize objectBufferSize{0};
  uint32_t diagCubeObjectIndex{std::numeric_limits<uint32_t>::max()};
  // Same vertex/index correspondence as vertexSlice, from the last submitted
  // frame. A null buffer reuses vertexSlice for ordinary rigid geometry.
  container::gpu::BufferSlice previousVertexSlice{};
  SceneDiagnosticCubeGeometry diagnosticCube{};
};

struct FrameDrawLists {
  const std::vector<DrawCommand> *opaqueDrawCommands{nullptr};
  const std::vector<DrawCommand> *transparentDrawCommands{nullptr};
  // Split draw lists let the recorder route fast GPU-driven single-sided draws
  // separately from mirrored-winding and no-cull/double-sided material paths.
  const std::vector<DrawCommand> *opaqueSingleSidedDrawCommands{nullptr};
  const std::vector<DrawCommand> *opaqueWindingFlippedDrawCommands{nullptr};
  const std::vector<DrawCommand> *opaqueDoubleSidedDrawCommands{nullptr};
  const std::vector<DrawCommand> *transparentSingleSidedDrawCommands{nullptr};
  const std::vector<DrawCommand> *transparentWindingFlippedDrawCommands{
      nullptr};
  const std::vector<DrawCommand> *transparentDoubleSidedDrawCommands{nullptr};
  const std::vector<DrawCommand> *hoveredDrawCommands{nullptr};
  const std::vector<DrawCommand> *selectedDrawCommands{nullptr};
  // Changes when the selected draw ranges change in place. Zero uses the
  // owning scene's object-data revision for canonical draw lists.
  uint64_t sourceRevision{0};
};

struct FrameBimFloorPlanOverlayState {
  bool enabled{false};
  bool depthTest{false};
  glm::vec3 color{0.02f, 0.02f, 0.02f};
  float opacity{0.85f};
  float lineWidth{1.0f};
};

struct FrameBimPointStyleState {
  bool enabled{true};
  bool depthTest{true};
  glm::vec3 color{0.0f, 0.72f, 1.0f};
  float opacity{0.7f};
  float pointSize{3.0f};
};

struct FrameBimCurveStyleState {
  bool enabled{true};
  bool depthTest{true};
  glm::vec3 color{1.0f, 0.72f, 0.0f};
  float opacity{0.75f};
  float lineWidth{2.0f};
};

struct FrameBimPointCurveStyleState {
  FrameBimPointStyleState points{};
  FrameBimCurveStyleState curves{};
};

struct FrameBimPointCloudPrimitivePassState {
  bool enabled{false};
  bool depthTest{true};
  // Placeholder preview is kept as an explicit fallback for old loader paths
  // that do not provide native point-list ranges.
  bool placeholderRangePreviewEnabled{false};
  glm::vec3 color{0.0f, 0.72f, 1.0f};
  float opacity{0.85f};
  float pointSize{3.0f};
};

struct FrameBimCurvePrimitivePassState {
  bool enabled{false};
  bool depthTest{true};
  // Placeholder preview is kept as an explicit fallback for old loader paths
  // that do not provide native line-list ranges.
  bool placeholderRangePreviewEnabled{false};
  glm::vec3 color{1.0f, 0.72f, 0.0f};
  float opacity{0.85f};
  float lineWidth{2.0f};
};

struct FrameBimPrimitivePassState {
  FrameBimPointCloudPrimitivePassState pointCloud{};
  FrameBimCurvePrimitivePassState curves{};
};

enum class FrameSectionClipCapHatchMode : uint32_t {
  None = 0,
  Diagonal = 1,
  Cross = 2,
};

struct FrameSectionBoxClipState {
  bool enabled{false};
  bool invert{false};
  uint32_t planeCount{0};
  std::array<glm::vec4, 6> planes{};
};

struct FrameSectionClipCapStyleState {
  bool enabled{false};
  bool fillEnabled{true};
  bool hatchEnabled{true};
  FrameSectionClipCapHatchMode hatchMode{
      FrameSectionClipCapHatchMode::Diagonal};
  glm::vec4 fillColor{0.06f, 0.08f, 0.10f, 0.82f};
  glm::vec4 hatchColor{0.85f, 0.72f, 0.32f, 0.95f};
  float hatchSpacing{0.25f};
  float hatchLineWidth{1.0f};
  float hatchAngleRadians{0.7853982f};
  float capOffset{0.0f};
  FrameSectionBoxClipState boxClip{};
};

struct FrameSectionClipCapGeometry {
  FrameSceneGeometry scene{};
  const std::vector<DrawCommand> *fillDrawCommands{nullptr};
  const std::vector<DrawCommand> *hatchDrawCommands{nullptr};
  const std::vector<BimSectionCapDrawStyle> *fillDrawStyles{nullptr};
  const std::vector<BimSectionCapDrawStyle> *hatchDrawStyles{nullptr};
  const std::vector<BimSectionMarkerLine> *sectionMarkerLines{nullptr};

  [[nodiscard]] bool valid() const {
    return scene.vertexSlice.buffer != VK_NULL_HANDLE &&
           scene.indexSlice.buffer != VK_NULL_HANDLE &&
           ((fillDrawCommands != nullptr && !fillDrawCommands->empty()) ||
            (hatchDrawCommands != nullptr && !hatchDrawCommands->empty()));
  }
};

struct FrameBimTechnicalElevationState {
  bool enabled{false};
  // Hidden-line elevation requires the filled depth buffer. Technical
  // elevation can also draw lines without depth testing.
  bool hiddenLineOverlay{true};
  bool depthTestLines{true};
  bool sectionCapsEnabled{true};
  bool capFillEnabled{true};
  bool capHatchingEnabled{true};
  glm::vec3 lineColor{0.02f, 0.025f, 0.03f};
  float lineWidth{1.25f};
  float overlayIntensity{0.95f};
};

struct FrameBimCoordinationMarkerState {
  bool issueMarkersEnabled{false};
  bool clashMarkersEnabled{false};
  bool depthTest{true};
  bool clashDepthTest{true};
  glm::vec3 issueColor{0.12f, 0.48f, 1.0f};
  glm::vec3 clashColor{1.0f, 0.16f, 0.05f};
  float issueOpacity{0.9f};
  float clashOpacity{1.0f};
  float issueLineWidth{3.0f};
  float clashLineWidth{4.0f};
};

struct FrameBimSectionPlaneVisualState {
  bool enabled{false};
  bool depthTest{true};
  glm::vec3 color{0.12f, 0.62f, 1.0f};
  float opacity{0.55f};
  float lineWidth{2.0f};
};

struct FrameBimResources {
  // BIM models use a separate render path so semantic overlays, selection, and
  // future IFC metadata can evolve without perturbing regular glTF draws.
  FrameSceneGeometry scene{};
  FrameDrawLists draws{};
  FrameDrawLists pointDraws{};
  FrameDrawLists curveDraws{};
  FrameDrawLists nativePointDraws{};
  FrameDrawLists nativeCurveDraws{};
  FrameDrawLists nativeCurveStrokeDraws{};
  FrameSceneGeometry coordinationMarkerScene{};
  FrameSceneGeometry sectionPlaneVisualScene{};
  const std::vector<DrawCommand> *coordinationIssueMarkerDrawCommands{nullptr};
  const std::vector<DrawCommand> *coordinationClashMarkerDrawCommands{nullptr};
  const std::vector<DrawCommand> *sectionPlaneVisualDrawCommands{nullptr};
  const std::vector<DrawCommand> *floorPlanDrawCommands{nullptr};
  // Filtered plan commands retain their immutable storage across frame copies.
  std::shared_ptr<const std::vector<DrawCommand>> floorPlanDrawCommandsOwner;
  FrameBimFloorPlanOverlayState floorPlan{};
  FrameBimServiceRouteDraws serviceRoutes{};
  FrameBimPointCurveStyleState pointCurveStyle{};
  FrameBimCoordinationMarkerState coordinationMarkers{};
  FrameBimSectionPlaneVisualState sectionPlaneVisual{};
  FrameBimPrimitivePassState primitivePasses{};
  FrameSectionClipCapStyleState sectionClipCaps{};
  FrameSectionClipCapGeometry sectionClipCapGeometry{};
  FrameBimTechnicalElevationState technicalElevation{};
  BimSunHoursOverlay sunHours{};
  uint32_t semanticColorMode{0};
  bool opaqueMeshDrawsUseGpuVisibility{false};
  bool transparentMeshDrawsUseGpuVisibility{false};
  bool nativePrimitiveDrawsUseGpuVisibility{false};
  bool nativePointDrawsUseGpuVisibility{false};
  bool nativeCurveDrawsUseGpuVisibility{false};
  bool nativeCurveStrokeDrawsUseGpuVisibility{false};
};

struct FrameCameraResources {
  // Camera plane data shared by passes that derive depth-space values.
  float nearPlane{0.1f};
  float farPlane{100.0f};
  bool orthographic{false};
};

struct FrameRegistryState {
  // Technique contracts describe what a technique can request. Runtime bindings
  // expose the actual per-frame Vulkan resources and pipeline handles.
  const FrameResourceRegistry *resourceContracts{nullptr};
  const FrameResourceRegistry *resourceBindings{nullptr};
  const PipelineRegistry *pipelineRecipes{nullptr};
  const PipelineRegistry *pipelineHandles{nullptr};
  const PipelineRegistry *pipelineLayouts{nullptr};
};

struct FrameDebugState {
  ScreenReflectionMode screenReflections{};
  DeferredLightingWireframeSettings wireframe{};
  container::gpu::NormalValidationSettings normalValidation{};
  bool geometryOverlay{false};
  bool temporalForceReactive{false};
  uint32_t displayMode{0};
  bool debugDirectionalOnly{false};
  bool debugVisualizePointLightStencil{false};
  bool debugFreezeCulling{false};
  bool wireframeRasterModeSupported{false};
  bool wireframeWideLinesSupported{false};
  bool lineListWideLinesSupported{false};

  [[nodiscard]] bool fullWireframe() const {
    return wireframe.enabled && wireframe.mode == DeferredLightingWireframeMode::Full;
  }
};

struct FrameScreenReflectionHistory {
  uint32_t cameraEpoch{};
  uint64_t materialRevision{};
  uint64_t lightRevision{};
  uint64_t primaryGeometryAsset{};
  uint64_t bimAsset{};
  uint64_t bimVisibilitySignature{};
  uint32_t bimSemanticColor{};
  bool gtaoEnabled{};
  bool operator==(const FrameScreenReflectionHistory&) const = default;
};

struct FramePushConstantState {
  container::gpu::BindlessPushConstants *bindless{nullptr};
  LightPushConstants *light{nullptr};
  WireframePushConstants *wireframe{nullptr};
  NormalValidationPushConstants *normalValidation{nullptr};
  SurfaceNormalPushConstants *surfaceNormal{nullptr};
  TransformGizmoPushConstants *transformGizmo{nullptr};
};

struct FrameShadowResources {
  // Shadow cascade framebuffers. GPU-cull buffers are owned by
  // ShadowCullManager, which keeps the frame parameter contract to high-level
  // pass services.
  RenderingPassHandle renderPass{VK_NULL_HANDLE};
  const RenderingTargetHandle *shadowFramebuffers{nullptr};
  const RenderingTargetHandle *localShadowFramebuffers{nullptr};
  const container::gpu::ShadowData *shadowData{nullptr};
  const container::gpu::LocalShadowData *localShadowData{nullptr};
  container::gpu::ShadowSettings shadowSettings{};
  uint32_t localShadowLayerCount{0};
  bool useGpuShadowCull{false};
  ShadowCullManager *shadowCullManager{nullptr};
  const ShadowManager *shadowManager{nullptr};
  // One secondary command buffer per shadow cascade, allocated from separate
  // worker command pools. When unavailable, shadows fall back to inline primary
  // command recording.
  bool useShadowSecondaryCommandBuffers{false};
  std::array<VkCommandBuffer, container::gpu::kShadowCascadeCount>
      shadowSecondaryCommandBuffers{};
};

struct FrameSwapchainResources {
  const std::vector<RenderingTargetHandle> *swapChainFramebuffers{nullptr};
};

struct FrameSensorTimestamps {
  enum Boundary : uint32_t { CaptureBegin, DepthBegin, DepthEnd, RgbBegin, RgbEnd, Count };
  VkQueryPool pool{VK_NULL_HANDLE};
  uint32_t firstQuery{};

  void reset(VkCommandBuffer cmd) const {
    if (pool) vkCmdResetQueryPool(cmd, pool, firstQuery, Count);
  }
  void record(VkCommandBuffer cmd, Boundary boundary) const {
    if (pool)
      vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, pool, firstQuery + boundary);
  }
};

enum class FrameBimFloorPlanRecording { None, SceneColor, Oit, OitMsaa, Presentation };

struct FrameScreenshotCapture {
  bool enabled{false};
  bool viewportOnly{false};
  bool sceneLinear{false};
  VkImage sourceImage{VK_NULL_HANDLE};
  VkBuffer readbackBuffer{VK_NULL_HANDLE};
  VkExtent2D extent{};
  FrameSensorTimestamps sensorTimestamps{};
  FrameBimFloorPlanRecording *bimFloorPlanRecording{nullptr};
  VkImageLayout sourceLayout{VK_IMAGE_LAYOUT_PRESENT_SRC_KHR};
};

struct FramePassServices {
  GaussianSplatPass* gaussianSplatPass{nullptr};
  RadianceFieldPass* radianceFieldPass{nullptr};
  std::function<bool(VkCommandBuffer,const FrameRecordParams&)> referencePathTrace{};
  std::function<void(VkCommandBuffer, const FrameRecordParams&)> sceneDataCapture{};
  PbrAuxiliaryPass *pbrAuxiliaryPass{nullptr};
  ScreenReflectionPass *screenReflectionPass{nullptr};
  VolumetricFogPass *volumetricFogPass{nullptr};
  RayShadowManager *rayShadowManager{nullptr};
  DdgiManager *ddgiManager{nullptr};
  VkDescriptorSet ddgiReadDescriptorSet{VK_NULL_HANDLE};
  GpuCullManager *gpuCullManager{nullptr};
  BimManager *bimManager{nullptr};
  BloomManager *bloomManager{nullptr};
  OpenVdbVolumeRenderer *openVdbVolumeRenderer{nullptr};
  TemporalManager *temporalManager{nullptr};
  RendererTelemetry *telemetry{nullptr};
  RenderPassGpuProfiler *gpuProfiler{nullptr};
  const LightingManager *lightingManager{nullptr};
  bool lightReceiverLinksActive{};
  const RenderGraph *renderGraph{nullptr};
};

struct FramePostProcessState {
  RenderingPassHandle renderPass{VK_NULL_HANDLE};
  container::gpu::ExposureSettings exposureSettings{};
  DisplayGrade displayGrade{};
  bool encodeSrgbOutput{false};
};

// All per-frame render state needed by FrameRecorder::record().
struct FrameRecordParams {
  FrameGaussianSplatState gaussianSplats{};
  FrameRadianceFieldState radianceFields{};
  FrameRuntimeResources runtime{};
  FrameSceneGeometry scene{};
  FrameBimResources bim{};
  FrameDrawLists draws{};
  FrameCameraResources camera{};
  FrameRegistryState registries{};
  FrameDebugState debug{};
  FramePushConstantState pushConstants{};
  FrameTransformGizmoState transformGizmo{};
  FrameShadowResources shadows{};
  FrameSwapchainResources swapchain{};
  FrameScreenshotCapture screenshot{};
  FramePassServices services{};
  FrameScreenReflectionHistory reflectionHistory{};
  VolumetricFogFrame volumetricFog{};
  FramePostProcessState postProcess{};
  ProviderSceneExtraction sceneExtraction{};
  FrameRecordLifecycleHooks lifecycle{};
  // Set by passes that initialize the full pick ID attachment and leave it shader-readable.
  bool *pickIdWritten{nullptr};
  std::optional<FsrFrameStage> injectedFsrFailure{};

  [[nodiscard]] const FrameResourceBinding *resourceBinding(
      RenderTechniqueId technique, std::string_view name) const;
  [[nodiscard]] const FrameImageBinding *imageBinding(
      RenderTechniqueId technique, std::string_view name) const;
  [[nodiscard]] const FrameBufferBinding *bufferBinding(
      RenderTechniqueId technique, std::string_view name) const;
  [[nodiscard]] const FrameFramebufferBinding *framebufferBinding(
      RenderTechniqueId technique, std::string_view name) const;
  [[nodiscard]] const FrameDescriptorBinding *descriptorBinding(
      RenderTechniqueId technique, std::string_view name) const;
  [[nodiscard]] const FrameSamplerBinding *samplerBinding(
      RenderTechniqueId technique, std::string_view name) const;
  [[nodiscard]] RenderingTargetHandle framebuffer(RenderTechniqueId technique,
                                          std::string_view name) const;
  [[nodiscard]] VkDescriptorSet descriptorSet(RenderTechniqueId technique,
                                              std::string_view name) const;
  [[nodiscard]] VkSampler sampler(RenderTechniqueId technique,
                                  std::string_view name) const;
  [[nodiscard]] VkPipeline pipelineHandle(RenderTechniqueId technique,
                                          std::string_view name) const;
  [[nodiscard]] VkPipelineLayout pipelineLayout(RenderTechniqueId technique,
                                                std::string_view name) const;
};

// Executes the active technique's prepared render graph into a command buffer.
// Technique-specific setup and teardown arrive through FrameRecordParams
// lifecycle hooks so FrameRecorder stays focused on shared graph execution.
class FrameRecorder {
public:
  FrameRecorder() = default;
  ~FrameRecorder() = default;

  // Records a complete frame into commandBuffer.
  void record(VkCommandBuffer commandBuffer,
              const FrameRecordParams &params) const;

  // Access the graph for external pass toggling or inspection.
  RenderGraph &graph() { return graph_; }
  const RenderGraph &graph() const { return graph_; }
  RenderGraphBuilder graphBuilder() { return RenderGraphBuilder(graph_); }

private:
  RenderGraph graph_;
};

} // namespace container::renderer
