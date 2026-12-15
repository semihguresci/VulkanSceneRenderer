#pragma once

#include "Container/app/AppConfig.h"
#include "Container/app/BimTwinHistoryReplay.h"
#include "Container/robotics/BimSensorLabels.h"
#include "Container/robotics/OpticalFlow.h"
#include "Container/renderer/pathtracing/ReferenceRestirMode.h"
#include "Container/robotics/SensorCamera.h"
#include "Container/robotics/StereoCorrespondence.h"
#include "Container/robotics/TwinTelemetry.h"

#include "Container/renderer/core/AssetStreamingDiagnostics.h"
#include "Container/utility/BimConstructionSchedule.h"
#include "Container/utility/BimTakeoff.h"
#include "Container/utility/BimCoordination.h"

#include <chrono>

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <future>
#include <stop_token>
#include <limits>
#include <memory>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <glm/vec2.hpp>
#include <glm/vec3.hpp>

#include "Container/app/SceneLightingDefaults.h"
#include "Container/app/GfxCapture.h"
#include "Container/renderer/bim/BimInspectionCache.h"
#include "Container/renderer/bim/BimGeometryAnalysis.h"
#include "Container/renderer/bim/BimServiceRouteOverlay.h"
#include "Container/renderer/core/PushConstantBlock.h"
#include "Container/renderer/core/RendererDeviceCapabilities.h"
#include "Container/renderer/core/RendererMsaa.h"
#include "Container/renderer/core/SensorCameraDataset.h"
#include "Container/renderer/debug/DebugRenderState.h"
#include "Container/renderer/effects/GaussianSplatFootprintFilter.h"
#include "Container/renderer/effects/VolumetricFogSettings.h"
#include "Container/renderer/lighting/EditableLight.h"
#include "Container/renderer/lighting/LightEditTypes.h"
#include "Container/utility/AssistantLightEdit.h"
#include "Container/renderer/lighting/LightLinking.h"
#include "Container/renderer/lighting/DdgiProbeVolume.h"
#include "Container/renderer/lighting/DdgiSettings.h"
#include "Container/renderer/lighting/DdgiSceneChanges.h"
#include "Container/renderer/pathtracing/ReferenceOidnSettings.h"
#include "Container/renderer/pathtracing/ReferencePathDisplayMode.h"
#include "Container/renderer/temporal/UpscaleMode.h"
#include "Container/renderer/picking/RenderSurfaceInteractionController.h"
#include "Container/renderer/resources/RenderResources.h"
#include "Container/renderer/scene/DrawCommand.h"
#include "Container/renderer/scene/RenderSetup.h"
#include "Container/renderer/scene/PhysicsDemoNodes.h"
#include "Container/renderer/scene/SceneState.h"
#include "Container/scene/MeshSceneProviderAssetAdapter.h"
#include "Container/utility/VulkanMemoryManager.h"
#include "Container/utility/ComputePipeline.h"
#include "Container/utility/SceneEditHistory.h"
#include "Container/geometry/GeometryLodSelection.h"
#include "Container/geometry/GeometryLodCache.h"
#include "Container/geometry/GltfAnimationRuntime.h"
#include "Container/geometry/GltfInteractivity.h"
#include "Container/geometry/GltfCameraAuthoring.h"
#include "Container/utility/GltfMaterialEditRequest.h"
#include "Container/utility/GltfMaterialBindingRequest.h"
#include "Container/utility/ObjectTransform.h"
#include "Container/utility/ResourceCatalogControls.h"
#include "Container/utility/CameraProjectionTarget.h"
#include "Container/utility/CameraViewPoseTarget.h"

struct GLFWwindow;

namespace container::util::ids { struct BimIdsAnalysis; }

namespace container::temporal {
struct CaptureReviewObject;
struct CaptureBimTakeoff;
enum class CaptureFsrFailure : uint8_t;
struct CaptureViewportPointer;
struct CaptureSample;
struct CaptureBimAnnotations;
struct CaptureBimViewpoint;
struct CaptureBimClash;
struct CaptureBimSunHours;
struct CaptureDdgiRoomPlan;
struct CaptureRenderSetup;
struct CaptureComfyUi;
struct CapturePhysicsJointCreate;
struct CaptureEvent;
struct CaptureLightTarget;
struct CaptureCameraMotion;
}
namespace container::ui {
struct BimFloorPlanOverlayState;
struct BimHardClashRunRequest;
struct BimCoordinationCommand;
struct RenderSetupRequest;
struct GltfAnimationControls;
struct CameraMotionRequest;
struct SceneNodeAuthoringRequest;
struct LightReceiverEditRequest;
struct MeasurementThicknessPreview;
struct ReviewInspectionRequest;
struct ReviewInspectionEvidenceRequest;
struct ReviewInspectionEvidenceResults;
struct ReviewInspectionEvidenceDetail;
struct ReviewInspectionCameraCandidate;
struct ReviewInspectionCameraEvidence;
enum class ReviewInspectionEvidenceScope;
struct ComponentAlignmentRequest;
struct GuiPanelBounds;
enum class SurfaceSelectionAction;
}
namespace container::util {
struct ReviewProject;
struct ReviewSceneAsset;
struct ReviewSceneObjects;
struct ReviewSceneVideo;
struct ReviewInspectionEvidence;
struct ReviewProjectRecoveryBase;
struct ReviewProjectRecoveryCandidate;
struct ReviewProjectSelection;
struct ReviewProjectSource;
struct ReviewMeasurement;
struct ReviewMeasurementAnchor;
struct ReviewMeasurementAnchorSource;
struct InspectionCharacteristic;
enum class ReviewMeasurementKind;
enum class ReviewMeasurementPlane;
enum class ReviewMeasurementStatus;
enum class ReviewMeasurementThicknessMode;
}
namespace container::asl { class PoseReplayScene; }
namespace container::geometry {
struct GltfLoadResult;
struct GltfSourceInventory;
namespace gltf { struct GltfMergeOptions; }
class OpenVdbVolumeSequence;
class OpenVdbAsyncVolumeSequence;
class OpenVdbSequencePlayback;
}
namespace container::robotics { struct GltfSensorLabelIdentity; struct CameraPlacementCandidate; }
namespace container::physics {
class PhysicsScene;
class PhysicsElementBindings;
struct PhysicsBodySettings;
}

// Forward declarations — full headers are only needed in RendererFrontend.cpp.

namespace container::renderer {
struct BopGeometry;
struct MeasurementSurfaceHit;
struct MeasurementSnapPoint;
struct MeasurementSourceFace;
class BloomManager;
class OpenVdbVolumeRenderer;
class TemporalManager;
class RayShadowManager;
class ReferencePathTracePass;
class DdgiManager;
class BimManager;
struct BimCoordinateReadout;
enum class BimDrawingExportMode;
enum class BimDisciplinePreset : uint32_t;
struct BimDrawFilter;
struct BimStoreySelectionView;
struct IfcCameraCoverageLayer;
struct BimPickHit;
struct BimCoordinationOverlayClashPair;
struct BimSunHoursOverlay;
class CameraController;
enum class ScenePrimitiveKind : uint32_t;
class CommandBufferManager;
class EnvironmentManager;
class ExposureManager;
class DeferredRasterFrameGraphContext;
class FrameResourceRegistry;
class FrameRecorder;
class FrameConcurrencyPolicy;
struct FrameRecordParams;
enum class FrameBimFloorPlanRecording;
class FrameResourceManager;
class GaussianSplatPass;
class RadianceFieldPass;
struct GaussianSplatLayerDraw;
class GraphicsPipelineBuilder;
class ShaderReloadCandidate;
class GpuCullManager;
class LightingManager;
struct SceneLightEdits;
struct ImportedSceneLightEdits;
class OitManager;
class PipelineRegistry;
class RenderPassGpuProfiler;
class RendererGpuMeasurementService;
class RendererMcpServer;
struct ComfyUiFrontendState;
class RenderTechnique;
enum class RenderTechniqueId;
class RenderTechniqueRegistry;
struct RenderSystemContext;
class RendererTelemetry;
struct RendererPassGpuTiming;
class GpuHardwareMonitor;
class SceneController;
class SceneProviderSynchronizer;
struct SceneProviderSyncInput;
struct MeshSceneProviderSyncInput;
struct GaussianSplatSceneProviderSyncInput;
struct RadianceFieldSceneProviderSyncInput;
class ShadowCullManager;
class ShadowManager;
class GltfDeformationPass;
class GpuHierarchyPass;
class RayInstanceTransformPass;
class PbrAuxiliaryPass;
class ScreenReflectionPass;
class VolumetricFogPass;
struct VulkanContextResult;
} // namespace container::renderer

namespace container::gpu {
class AllocationManager;
class FrameSyncManager;
class PipelineManager;
class SwapChainManager;
struct ExposureSettings;
} // namespace container::gpu

namespace container::scene {
class SceneGraph;
class SceneManager;
struct AuthoredLightBinding;
struct GeometryAlignmentResult;
class SceneProviderRegistry;
} // namespace container::scene

namespace container::ui {
class GuiManager;
struct GuiPanelBounds;
struct ViewpointSnapshotState;
struct ViewpointComponentVisibility;
} // namespace container::ui

namespace container::window {
class InputManager;
} // namespace container::window

namespace container::renderer {

// Groups all construction parameters for RendererFrontend.
struct RendererFrontendCreateInfo {
  VulkanContextResult *ctx{nullptr};
  container::gpu::PipelineManager *pipelineManager{nullptr};
  container::gpu::AllocationManager *allocationManager{nullptr};
  container::gpu::SwapChainManager *swapChainManager{nullptr};
  CommandBufferManager *commandBufferManager{nullptr};
  const container::app::AppConfig *config{nullptr};
  GLFWwindow *nativeWindow{nullptr};
  container::window::InputManager *inputManager{nullptr};
};

// Desktop adapter. Composes application settings, editor state, input and
// presentation with the window-independent renderer runtime.
class RendererFrontend {
public:
  explicit RendererFrontend(RendererFrontendCreateInfo info);

  ~RendererFrontend();
  RendererFrontend(const RendererFrontend &) = delete;
  RendererFrontend &operator=(const RendererFrontend &) = delete;

  // Full initialization: render passes → pipelines → scene → sync primitives.
  void initialize();

  // Submit one scene frame. Returns false when the caller should retry after recovery.
  bool drawFrame(bool &framebufferResized);

  // Handle window resize / suboptimal swapchain.
  void handleResize(std::optional<VkFormat> requestedFormat = std::nullopt);
  void resizeOffscreen(VkExtent2D extent);

  // Process keyboard / camera input for this tick.
  void processInput(float deltaTime, bool useViewportInput = true);

  // Capture the next submitted frame as an sRGB PNG or scene-linear EXR.
  void requestScreenshot(std::filesystem::path outputPath, bool viewportOnly = false,
                         std::optional<uint32_t> referenceSampleTarget = std::nullopt,
                         bool sceneData = false);
  void beginSensorCameraCapture(const std::filesystem::path& directory);
  void writeGltfSensorLabelTemplate(const std::filesystem::path& destination);
  enum class SensorCameraEye : uint8_t { Left, Right };
  void requestSensorCameraFrame(const container::robotics::SensorCameraFrame& frame,
                                SensorCameraEye eye = SensorCameraEye::Left);
  void finishSensorCameraCapture();
  void restoreSensorCameraModel();
  void saveSceneModel(const std::filesystem::path& outputPath, bool keepLinks = false);
  bool selectMaterialVariant(std::optional<size_t> variant,bool recordHistory=true);
  void applyTemporalCapture(const container::temporal::CaptureSample &sample);
  void applyCaptureViewportPointer(const container::temporal::CaptureViewportPointer& pointer);
  [[nodiscard]] bool comfyUiCapturePending() const;
  void writeCaptureTelemetry(const std::filesystem::path &path,
                             std::optional<glm::uvec2> depthProbe = std::nullopt,
                             std::optional<uint32_t> referenceSampleTarget = std::nullopt);
  void startGfxCapture();
  void gfxCaptureTick(uint64_t tick, bool skipped);
  [[nodiscard]] bool gfxCaptureComplete() const;

  // Scene operations forwarded from the application.
  bool reloadSceneModel(const std::string &path, float importScale = 1.0f);
  // Deterministic captures settle requests while continuing event/UI processing.
  void settlePendingModelLoads();
  void waitForModelUploadChunks(uint32_t chunkCount);

  // Shutdown: wait idle and release all Vulkan resources in dependency order.
  void shutdown();
  void finishReviewRecovery(bool clean) noexcept;

  // Access debug state (allows the application to expose toggles if needed).
  DebugRenderState &debugState() { return debugState_; }
  const DebugRenderState &debugState() const { return debugState_; }

  const SceneState &sceneState() const { return sceneState_; }

private:
  std::unique_ptr<container::asl::PoseReplayScene> aslPoseReplay_;
  std::unique_ptr<container::geometry::OpenVdbVolumeSequence> vdbSequence_;
  std::unique_ptr<container::geometry::OpenVdbAsyncVolumeSequence> vdbAsyncSequence_;
  std::unique_ptr<container::geometry::OpenVdbSequencePlayback> vdbPlayback_;
  std::optional<size_t> vdbLoadedFrame_{};
  std::optional<size_t> vdbUploadingFrame_{};
  uint64_t vdbUploadSubmitted_{0}, vdbUploadPublished_{0}, vdbUploadDiscarded_{0};
  void updateOpenVdbSequence();
  struct ModelLoadState;
  std::unique_ptr<ModelLoadState> modelLoad_;
  struct IfcFederationSession;
  std::shared_ptr<IfcFederationSession> ifcFederation_;
  struct ReviewProjectSession;
  struct ReviewHandoffSession;
  struct ReviewInspectionSession;
  struct PreparedReviewProjectSource;
  struct CapturedReviewProject;
  struct ReviewRecoveryState;
  std::shared_ptr<ReviewProjectSession> reviewProject_;
  std::shared_ptr<ReviewHandoffSession> reviewHandoff_;
  struct AuthoredScene;
  std::shared_ptr<AuthoredScene> authoredScene_;
  struct AuthoredBimInstance {
    uint64_t id;
    const util::ReviewSceneAsset* asset;
    glm::dmat4 world;
    bool visible;
  };
  struct AuthoredBim;
  std::shared_ptr<AuthoredBim> authoredBim_;
  uint64_t portableAuthoredMeshGraph_{};
  std::shared_ptr<ReviewInspectionSession> reviewInspection_;
  struct ExplodedAssemblyState;
  std::shared_ptr<ExplodedAssemblyState> explodedAssembly_;
  struct AssemblyPartsState;
  std::shared_ptr<AssemblyPartsState> assemblyParts_;
  std::shared_ptr<ReviewRecoveryState> reviewRecovery_;
  std::optional<std::array<uint64_t, 7>> reviewMeasurementObservationWitness_;
  struct SceneMergeHistory;
  struct SceneMergeBudget;
  std::shared_ptr<SceneMergeBudget> mergeBudget_;
  enum class MergeRequestOutcome { Idle, Pending, Committed, Failed };
  struct MergeRequestState {
    uint64_t requestId{}, sourceReadCount{}, publications{};
    MergeRequestOutcome outcome{MergeRequestOutcome::Idle};
    std::string error, parentName;
  } mergeRequest_;
  std::vector<std::weak_ptr<SceneMergeHistory>> mergeReceipts_;
  std::weak_ptr<SceneMergeHistory> lastCommittedMerge_;
  void appendGltfMergeTelemetry(nlohmann::json& json) const;
  bool mergeSceneModel(const std::string& path,
      const container::geometry::gltf::GltfMergeOptions& options,
      const container::geometry::GltfLoadResult* prepared = nullptr, uint32_t* projectRoot = nullptr,
      bool trustedLocal = false);
  bool duplicateSceneNode(uint32_t node, std::optional<std::string> name = std::nullopt, uint32_t* projectRoot = nullptr);
  uint32_t addScenePrimitive(ScenePrimitiveKind kind, std::string name = {},
      std::optional<uint32_t> parent = std::nullopt);
  bool reparentSceneNode(uint32_t node, std::optional<uint32_t> parent);
  container::util::SceneEditHistory::ReparentActions prepareSceneReparent(
      uint32_t node, const container::util::SceneEditHistory::Placement& before,
      const container::util::SceneEditHistory::Placement& after);
  bool commitSceneAddition(std::shared_ptr<SceneMergeHistory> state,
      std::string label, uint64_t beforeBytes, uint64_t usedBytes,
      std::optional<uint32_t> selection, bool imported, bool recordHistory = true);
  bool replaySceneMerge(SceneMergeHistory& state, bool redo);
  bool publishSceneMerge(SceneMergeHistory& state,
      container::scene::SceneGraph& candidate,
      container::scene::SceneGraph::PreparedAppend* append,
      container::scene::SceneGraph::PreparedTailChange* tail, bool redo);
  [[nodiscard]] SceneProviderSyncInput buildSceneProviderSyncInput(const MeshSceneProviderSyncInput* preparedMesh = nullptr);
  struct MaterialEditHistory;
  struct PendingMaterialGesture;
  struct MaterialPublication;
  struct MaterialBindingHistory;
  struct MaterialBindingBudget;
  struct MaterialTextureHistory;
  struct MaterialRetirementHistory;
  struct ResourceRetirementHistory;
  struct ResourceCatalogPreview;
  std::shared_ptr<ResourceCatalogPreview> resourceCatalogPreview_;
  std::shared_ptr<PendingMaterialGesture> materialGesture_;
  std::shared_ptr<MaterialBindingBudget> materialBindingBudget_;
  uint64_t materialPublications_{};
  int32_t lastEditedSourceMaterial_{-1};
  uint32_t materialInspectorBinding_{UINT32_MAX};
  uint32_t materialCatalogRuntime_{UINT32_MAX};
  uint64_t materialCatalogAsset_{};
  std::string materialCatalogError_;
  std::optional<container::ui::MaterialInspectorTarget> materialEditErrorTarget_;
  std::string materialEditError_;
  std::optional<container::ui::ResourceCatalogTarget> resourceCatalogSelection_;
  std::string resourceCatalogError_;
  std::string materialTextureError_;
  int32_t materialTextureErrorSource_{-1};
  uint64_t materialTextureErrorAsset_{};
  bool authorMaterial(const container::material::GltfMaterialEditRequest& request);
  bool authorMaterialTexture(const container::material::GltfMaterialTextureEditRequest& request);
  bool replayMaterialTexture(const MaterialTextureHistory&,bool forward);
  bool authorMaterialRetirement(uint32_t runtimeMaterial,int32_t sourceMaterial,
      std::optional<uint64_t> expectedAuthoredRevision=std::nullopt);
  bool replayMaterialRetirement(const MaterialRetirementHistory&,bool retired);
  bool authorResourceRetirement(const container::ui::ResourceRetirementRequest&);
  bool replayResourceRetirement(const ResourceRetirementHistory&,bool retired);
  void refreshResourceCatalog();
  bool publishMaterialEdit(const container::geometry::gltf::GltfMaterialAuthoringPlan&);
  bool publishMaterialTransaction(MaterialPublication&);
  bool authorMaterialBinding(const container::material::GltfMaterialBindingRequest&);
  bool replayMaterialBinding(const MaterialBindingHistory&, bool redo);
  bool replayMaterialEdit(const MaterialEditHistory&,container::geometry::gltf::GltfMaterialEditSide);
  void finishMaterialGesture();
  void refreshMaterialInspector();
  void processMaterialEditRequests();
  void appendMaterialAuthoringTelemetry(nlohmann::json&) const;
  void appendMaterialTextureTelemetry(nlohmann::json&) const;
  void pumpModelLoadProgress(std::string_view stage, bool render = true);
  void drawModelLoadProgressFrame();
  container::capture::Journal gfxJournal_;
  [[nodiscard]] nlohmann::json captureTelemetry() const;
  [[nodiscard]] nlohmann::json captureSceneRevisions() const;
  [[nodiscard]] const container::ui::BimFloorPlanOverlayState *
  effectiveBimFloorPlanSettings() const;
  void exportBimDrawingSvg(
      std::string_view path, BimDrawingExportMode mode, float paperWidthMm,
      float paperHeightMm, double scale, bool legacyPlan) const;
  [[nodiscard]] BimServiceRouteOverlaySettings effectiveBimServiceRouteSettings() const;
  [[nodiscard]] BimServiceRouteOverlaySettings visibleBimServiceRouteSettings() const;
  [[nodiscard]] BimPickHit pickBimServiceRoute(
      double cursorX, double cursorY, const BimServiceRouteOverlaySettings &settings,
      const BimDrawFilter &filter, bool sectionEnabled, glm::vec4 sectionPlane,
      const container::gpu::SceneClipState &boxClip) const;
  [[nodiscard]] BimStoreySelectionView effectiveBimStoreyFilter() const;
  [[nodiscard]] bool effectiveSectionPlaneEquation(glm::vec4 &plane) const;
  [[nodiscard]] container::gpu::SceneClipState effectiveSceneBoxClip() const;
  void appendBimFloorPlanTelemetry(
      nlohmann::json &json, const FrameRecordParams *frame = nullptr) const;
  void appendRecordedBimFloorPlanTelemetry(nlohmann::json &json) const;
  void appendBimServiceRouteTelemetry(
      nlohmann::json &json, const FrameRecordParams *frame = nullptr) const;
  [[nodiscard]] container::gpu::ExposureSettings effectiveExposureSettings() const;
  std::optional<float> captureExposure_{};
  std::optional<UpscaleSelection> captureUpscaling_{};
  struct UpscaleResourceRequest {
    UpscaleSelection selection{};
    bool eligible{};
    bool infiniteFar{};
    bool operator==(const UpscaleResourceRequest&) const = default;
  };
  struct FsrNativeFallback {
    UpscaleSelection selection;
    std::string status;
  };
  UpscaleResourceRequest upscaleResourceRequest_{};
  std::string upscaleViewportStatus_{};
  std::optional<FsrNativeFallback> fsrNativeFallback_;
  std::optional<container::temporal::CaptureFsrFailure> captureFsrFailure_;
  float temporalFrameMilliseconds_{1000.0f / 60.0f};
  float pendingFsrFrameMilliseconds_{};
  std::optional<glm::vec4> captureSectionPlane_{};
  std::optional<container::gpu::SceneClipState> captureBoxClip_{};
  std::optional<uint32_t> captureBimHiddenObject_{};
  std::shared_ptr<const container::ui::ViewpointSnapshotState> captureBimViewpoint_{};
  std::optional<int> captureBimLodBias_{};
  std::optional<uint32_t> pendingDdgiSceneFit_{};
  std::optional<DdgiProbeVolumeDesc> fittedDdgiVolume_{};
  glm::vec3 ddgiFitBoundsMin_{}, ddgiFitBoundsMax_{};
  uint32_t ddgiFitProbeBudget_{0}, ddgiFitProbeCount_{0};
  uint64_t ddgiFitPayloadBytes_{0};
  std::string ddgiFitStatus_{"No scene fit requested"};
  DdgiSceneChangeTracker ddgiSceneChanges_{};
  uint64_t ddgiTrackedSceneRevision_{0};
  void fitDdgiToActiveScene(uint32_t maxProbes);
  void processPendingDdgiSceneFit();
  void fitDdgiDetailToSelection(uint32_t maxProbes, std::string_view nodeName = {});
  void processPendingDdgiDetailFit();
  void processDdgiBimRoomPlan();
  void startDdgiBimRoomPlan(uint32_t maxProbes, bool wait = false);
  void pollDdgiBimRoomPlan(bool wait = false);
  void applyDdgiBimRoomPlan();
  void discardDdgiBimRoomPlan();
  void publishDdgiBimRoomPlanUi();
  void appendDdgiBimRoomPlanTelemetry(nlohmann::json& json) const;
  void applyCaptureDdgiRoomPlan(const container::temporal::CaptureDdgiRoomPlan& event);
  [[nodiscard]] std::string ddgiActiveSceneIdentity() const;
  void processPendingDdgiPreset();
  std::optional<uint64_t> temporalClipRevision_{};
  bool captureAcquireOutOfDate_{false}, capturePresentSuboptimal_{false};
  std::optional<glm::mat4> captureObjectBase_{};
  uint32_t captureObjectNode_{std::numeric_limits<uint32_t>::max()};
  std::optional<std::pair<uint64_t, uint32_t>> captureNodeGizmoTarget_;
  // Owned subsystems are listed roughly in construction/use order. shutdown()
  // releases them in dependency-aware order because many destructors touch
  // Vulkan objects owned by earlier services.
  struct OwnedSubsystems {
    std::unique_ptr<RenderPassManager> renderPassManager;
    std::unique_ptr<OitManager> oitManager;
    std::unique_ptr<FrameResourceManager> frameResourceManager;
    std::unique_ptr<container::scene::SceneManager> sceneManager;
    std::unique_ptr<BimManager> bimManager;
    std::unique_ptr<SceneController> sceneController;
    std::unique_ptr<GltfDeformationPass> gltfDeformationPass;
    std::unique_ptr<GpuHierarchyPass> gpuHierarchyPass;
    std::unique_ptr<RayInstanceTransformPass> gpuRayInstancePass;
    std::unique_ptr<PbrAuxiliaryPass> pbrAuxiliaryPass;
    std::unique_ptr<ScreenReflectionPass> screenReflectionPass;
    std::unique_ptr<GaussianSplatPass> gaussianSplatPass;
    std::unique_ptr<RadianceFieldPass> radianceFieldPass;
    std::unique_ptr<VolumetricFogPass> volumetricFogPass;
    std::unique_ptr<CameraController> cameraController;
    std::unique_ptr<LightingManager> lightingManager;
    std::unique_ptr<ShadowCullManager> shadowCullManager;
    std::unique_ptr<ShadowManager> shadowManager;
    std::unique_ptr<EnvironmentManager> environmentManager;
    std::unique_ptr<GpuCullManager> gpuCullManager;
    std::unique_ptr<BloomManager> bloomManager;
    std::unique_ptr<OpenVdbVolumeRenderer> openVdbVolumeRenderer;
    std::unique_ptr<TemporalManager> temporalManager;
    std::unique_ptr<RayShadowManager> rayShadowManager;
    std::unique_ptr<ReferencePathTracePass> referencePathTracePass;
    std::unique_ptr<DdgiManager> ddgiManager;
    std::unique_ptr<ExposureManager> exposureManager;
    std::unique_ptr<GraphicsPipelineBuilder> pipelineBuilder;
    std::unique_ptr<FrameRecorder> frameRecorder;
    std::unique_ptr<DeferredRasterFrameGraphContext>
        deferredRasterFrameGraphContext;
    std::unique_ptr<FrameResourceRegistry> frameResourceRegistry;
    std::unique_ptr<FrameResourceRegistry> frameRuntimeResourceRegistry;
    std::unique_ptr<PipelineRegistry> pipelineRegistry;
    std::unique_ptr<SceneProviderSynchronizer> sceneProviderSynchronizer;
    std::unique_ptr<container::scene::SceneProviderRegistry>
        sceneProviderRegistry;
    RendererDeviceCapabilities deviceCapabilities{
        RendererDeviceCapabilities::rasterOnly()};
    std::unique_ptr<RenderTechniqueRegistry> techniqueRegistry;
    RenderTechnique *activeTechnique{nullptr};
    std::unique_ptr<RenderPassGpuProfiler> renderPassGpuProfiler;
    std::unique_ptr<RendererGpuMeasurementService> gpuMeasurement;
#ifdef CONTAINER_ENABLE_RENDERER_MCP
    std::unique_ptr<RendererMcpServer> mcpServer;
#endif
    std::unique_ptr<RendererTelemetry> rendererTelemetry;
    std::unique_ptr<GpuHardwareMonitor> gpuHardwareMonitor;
    std::unique_ptr<container::ui::GuiManager> guiManager;
    std::unique_ptr<container::gpu::FrameSyncManager> frameSyncManager;
  };

  // External services passed in at construction. These must outlive the
  // frontend; they wrap the device, swapchain, allocator, command pool, and
  // app configuration supplied by the application layer.
  struct BorrowedServices {
    VulkanContextResult &ctx;
    container::gpu::PipelineManager &pipelineManager;
    container::gpu::AllocationManager &allocationManager;
    container::gpu::SwapChainManager &swapChainManager;
    CommandBufferManager &commandBufferManager;
    const container::app::AppConfig &config;
    GLFWwindow *nativeWindow{nullptr};
    container::window::InputManager &inputManager;
  };

  OwnedSubsystems subs_;
  BorrowedServices svc_;
  VolumetricFogSettings volumetricFogSettings_;
  GaussianSplatFootprintFilter gaussianSplatFilter_;
  std::string volumetricFogStatus_;
  std::string screenReflectionUnavailableReason_;

  bool referencePathActive() const;
  [[nodiscard]] ReferencePathDisplayMode referencePathDisplay() const;
  [[nodiscard]] ReferenceRestirMode referenceRestirMode() const;
  struct PreparedReferencePath {
    std::unique_ptr<ReferencePathTracePass> pass;
    uint64_t shaderGeneration{};
    VkDescriptorSetLayout materials{};
    VkDescriptorSetLayout lights{};
  };
  PreparedReferencePath preparedInlinePath_;
  PreparedReferencePath preparedNativePath_;
  bool interactiveNativePathRequested_{};
  [[nodiscard]] bool referencePipelineMatches(const PreparedReferencePath&) const;
  void processInteractiveNativePath();
  void setInteractiveNativePathRequested(bool requested);
  void ensureReferencePathResources();
  bool recordReferencePathTrace(VkCommandBuffer, const FrameRecordParams&);
  void finishReferencePathTrace(VkCommandBuffer);
  void collectReferenceDiagnostics(uint32_t imageIndex);
  void updateReferenceSampleBudget(float lightingMs, uint32_t samples,
                                   uint64_t generation, uint64_t epoch);
  void updateReferenceColorSource(uint32_t imageIndex, bool sceneLinear);
  void publishReferenceColorBinding(uint32_t imageIndex);
  // The caller must drain in-flight frames before retiring these views.
  void retireReferencePathResources(bool restoreColorBindings = true);
  [[nodiscard]] ReferenceOidnSettings referenceDenoising() const;
  std::vector<bool> referenceColorBound_;
  std::vector<uint64_t> referenceDiagnosticSeen_;
  uint64_t referenceDiagnosticEpoch_{}, referenceUnsupported_{}, referenceRejected_{};
  uint32_t referenceExperimentalMaterialFallbacks_{};
  bool referenceRecorded_{};
  uint64_t referenceTimingGeneration_{};
  std::optional<uint32_t> referenceAdaptiveBatch_;
  std::optional<float> referenceTimedLightingMs_;
  std::optional<float> referenceFocusDistanceOverride_;
  std::optional<ReferenceOidnSettings> referenceDenoisingOverride_;
  std::optional<ReferencePathDisplayMode> referencePathDisplayOverride_;
  bool referenceAutofocusRequested_{};
  std::string referenceAutofocusStatus_;
  std::string referenceStatus_;

  // ---- grouped state
  // ----------------------------------------------------------
  RenderResources resources_{};
  PushConstantBlock pushConstants_{};
  VkSampleCountFlagBits msaaSampleCount_{VK_SAMPLE_COUNT_1_BIT};
  VkSampleCountFlags msaaSampleMask_{VK_SAMPLE_COUNT_1_BIT};
  RendererDepthStencilResolve msaaDepthStencilResolve_{};
  std::vector<uint32_t> supportedMsaaSamples_{1u};
  std::optional<VkSampleCountFlagBits> pendingMsaaSampleCount_{};
  struct RenderTechniqueChange {
    RenderTechniqueId technique;
    bool scriptedCapture{false};
  };
  std::optional<RenderTechniqueChange> pendingRenderTechniqueChange_{};

  // GPU buffers backing the camera UBO and per-object SSBO.
  struct SceneBufferState {
    std::vector<container::gpu::AllocatedBuffer> cameras;
    std::vector<container::gpu::AllocatedBuffer> objects;
    std::vector<size_t> objectCapacities;
    container::gpu::CameraData cameraData{};
    std::vector<bool> shadowObjectDescriptorReady;
  };
  SceneBufferState buffers_{};

  container::scene::SceneGraph sceneGraph_{};
  std::unique_ptr<container::util::SceneEditHistory> sceneEdits_{};
  std::unique_ptr<container::geometry::gltf::AnimationPlayer> gltfAnimation_{};
  std::unique_ptr<container::geometry::gltf::GltfInteractivity> gltfInteractivity_;
  std::string gltfInteractivityError_;
  std::vector<size_t> gltfInteractivityHoverChain_;
  struct GltfInteractivityRequest {
    std::optional<bool> playing;
    bool reset{};
    std::optional<std::string> event;
  } gltfInteractivityRequest_;
  double pendingGltfAnimationDeltaSeconds_{};
  uint64_t gltfAnimationGraphIdentity_{};
  std::optional<size_t> gltfAnimationCameraNode_{};
  std::optional<container::geometry::gltf::AnimatedCameraState> gltfAnimationCamera_{};
  std::optional<container::geometry::gltf::AnimatedCameraState> neuralCaptureCamera_;
  bool gltfCameraChoicesDirty_{};
  bool sceneEditPublicationPending_{false};
  uint64_t materialVariantGraphIdentity_{};
  std::optional<int> captureMaterialVariant_{};
  std::shared_ptr<const container::ui::BimFloorPlanOverlayState> captureBimFloorPlan_;
  std::optional<BimServiceRouteOverlaySettings> captureBimServiceRoutes_;
  std::optional<std::string> captureBimStoreyFilter_;
  std::string captureBimStoreyIdFilter_;
  std::shared_ptr<const container::temporal::CaptureBimAnnotations> captureBimAnnotations_;
  std::string captureSceneHistory_{};
  uint64_t gltfSceneGraphIdentity_{};
  size_t savedGltfScene_{};
  [[nodiscard]] bool nativeSceneDirty() const;
  void markNativeSceneSaved();
  struct CaptureGltfSceneRequest {
    size_t index;
    bool expectRejection;
  };
  std::optional<CaptureGltfSceneRequest> captureGltfScene_;
  std::string gltfSceneSelectionError_;
  std::map<size_t,std::shared_ptr<SceneLightEdits>> gltfSceneLightEdits_{};
  std::shared_ptr<ImportedSceneLightEdits> gltfImportedLightEdits_{};
  void updateGltfSceneState();
  void processGltfSceneRequest();
  void selectGltfScene(size_t index, bool expectRejection = false);
  void setSceneIsolation(std::optional<uint32_t> root);
  void captureImportedLightEdits();
  void refreshGltfCameraChoices();
  static void setGltfCameraChoices(const container::scene::SceneGraph&, const tinygltf::Model&,
      container::ui::GltfAnimationControls&);
  void updateMaterialVariantState();
  void processMaterialVariantRequest();
  uint64_t nextViewportEditGesture_{uint64_t{1} << 63};
  void ensureSceneEditHistory();
  void processSceneNodeAuthoringRequest();
  bool authorSceneNode(const container::ui::SceneNodeAuthoringRequest& request);
  bool retireSceneNode(uint32_t selected);
  struct SceneRetirementHistory;
  struct SceneRetirementBudget;
  std::shared_ptr<SceneRetirementBudget> sceneRetirementBudget_;
  bool replaySceneRetirement(SceneRetirementHistory& state, bool retired);
  void publishSceneRetirementRefresh();
  std::shared_ptr<SceneRetirementHistory> pendingSceneRetirement_;
  void resetGltfAnimation(bool applyStartupOptions = false);
  void updateGltfAnimation();
  void publishGltfAnimationChanges(const container::geometry::gltf::AnimationDirtySet&);
  void resetGltfInteractivity();
  void pauseGltfInteractivity();
  container::geometry::gltf::AnimationDirtySet updateGltfInteractivity(double delta, bool& discontinuity);
  std::vector<size_t> gltfInteractivityAncestors(uint32_t node) const;
  void queueGltfInteractivitySelection(uint32_t node, std::optional<glm::vec3> point);
  void updateGltfInteractivityHover(uint32_t node);
  void appendGltfInteractivityTelemetry(nlohmann::json&) const;
  struct CameraProjectionHistory;
  struct CameraProjectionHistoryBudget;
  struct CameraProjectionInspectorCache;
  std::shared_ptr<CameraProjectionHistoryBudget> cameraProjectionHistoryBudget_;
  std::shared_ptr<CameraProjectionInspectorCache> cameraProjectionInspectorCache_;
  uint64_t cameraProjectionPublications_{};
  [[nodiscard]] uint32_t cameraGraphNode(size_t sourceNode) const;
  [[nodiscard]] size_t cameraNodeByName(std::string_view) const;
  bool setGltfCameraNode(std::optional<size_t>);
  bool authorCameraProjection(const container::scene::CameraProjectionTarget&,
      const container::geometry::gltf::GltfCameraProjectionPatch&);
  bool authorCameraProjectionSource(int32_t,const container::geometry::gltf::GltfCameraProjectionPatch&,
      std::optional<uint64_t> expectedRevision);
  bool replayCameraProjection(const CameraProjectionHistory&,container::geometry::gltf::GltfCameraEditSide);
  void refreshCameraProjectionInspector();
  void processCameraProjectionRequests();
  void appendCameraProjectionTelemetry(nlohmann::json&) const;
  struct CameraViewPoseHistory;
  struct CameraViewPoseHistoryBudget;
  struct CameraViewPoseViewState;
  struct CameraViewPosePublication;
  std::shared_ptr<CameraViewPoseHistoryBudget> cameraViewPoseHistoryBudget_;
  std::shared_ptr<CameraViewPoseViewState> cameraViewPoseViewState_;
  std::optional<container::scene::CameraViewPoseTarget> cameraViewPoseDestination_;
  uint64_t cameraViewPosePublications_{},cameraViewPoseViewRevision_{};
  [[nodiscard]] glm::mat4 cameraViewportUnjitteredView() const;
  [[nodiscard]] uint64_t refreshCameraViewPoseViewRevision();
  void updateCameraViewPoseDestination();
  void refreshCameraViewPoseInspector();
  void processCameraViewPoseRequests();
  bool authorCameraViewPose(const container::scene::CameraViewPoseTarget&,uint64_t expectedViewRevision);
  bool authorCameraViewPoseSource(int32_t,std::optional<uint64_t> expectedCameraRevision);
  bool replayCameraViewPose(const CameraViewPoseHistory&,container::geometry::gltf::GltfCameraEditSide);
  bool publishCameraViewPose(CameraViewPosePublication&,const glm::mat4* currentView);
  void appendCameraViewPoseTelemetry(nlohmann::json&) const;
  struct CameraMotionHistory;
  void refreshCameraMotionInspector();
  void processCameraMotionRequests();
  void applyCaptureCameraMotion(const container::temporal::CaptureCameraMotion&);
  void authorCameraMotion(const container::ui::CameraMotionRequest&);
  bool replayCameraMotion(const CameraMotionHistory&, bool apply);
  void appendCameraMotionTelemetry(nlohmann::json&) const;
  struct LightEditHistory;
  struct LightEditHistoryBudget;
  struct PendingLightGesture;
  struct LightEditPublication;
  struct PendingCaptureLight;
  std::shared_ptr<LightEditHistoryBudget> lightEditHistoryBudget_;
  std::shared_ptr<PendingLightGesture> lightEditGesture_;
  std::shared_ptr<PendingCaptureLight> pendingCaptureLight_;
  std::optional<EditableLightId> pendingLightSelection_;
  std::unique_ptr<container::ui::assistant::LightIntensityProposalController> assistantLightProposals_;
  std::string lightEditError_;
  std::vector<LightReceiverCollection> lightReceiverCollections_;
  uint64_t lightReceiverCollectionRevision_{};
  std::optional<std::array<uint64_t, 6>> resolvedLightReceiverSources_;
  std::vector<uint32_t> lightReceiverWords_;
  uint64_t lightReceiverGpuGeneration_{};
  VkDeviceAddress lightReceiverFrameAddress_{};
  void onLightReceiverCollectionsChanged() noexcept;
  void prepareLightReceiverLinks(uint32_t imageIndex);
  uint64_t lightEditPublications_{},lightEditHistoryCommits_{},lightEditHistoryReplays_{};
  uint64_t nextLightGizmoGesture_{uint64_t{1}<<62};
  uint64_t lastFinishedLightGesture_{};
  [[nodiscard]] bool lightEditGestureActive() const noexcept;
  void finishLightEditInput();
  void finishEditGestures();
  void finishSceneTransformGesture(bool cancel = false);
  void refreshLightEditInspector();
  void refreshLightReceiverEditor();
  void reportLightEditError(std::string_view);
  void selectLightForEditing(EditableLightId);
  void processLightEditRequests();
  [[nodiscard]] std::optional<container::ui::assistant::LightIntensityContext> assistantLightEditContext() const;
  container::ui::assistant::LightIntensityView handleAssistantLightEdit(
      const container::ui::assistant::LightIntensityAction&);
  void processAssistantLightEdit();
  bool authorLightEditRequest(const LightEditRequest&);
  bool authorLightReceiverEdit(const container::ui::LightReceiverEditRequest&);
  bool authorManualLightAdd(EditableLightType);
  void finishLightEditGesture(bool cancel=false);
  bool replayLightEdit(LightEditHistory&,bool applied);
  bool publishLightEdit(LightEditPublication&);
  void beginLightGizmoGesture(container::ui::ViewportTool,
      container::ui::TransformSpace,container::ui::TransformAxis,bool snapEnabled);
  void endLightGizmoGesture();
  void cancelLightGizmoGesture(RenderSurfaceInteractionController::TransformGestureCancelReason);
  bool applyLightGizmoControls(container::ui::ViewportTool,container::ui::TransformAxis,
      const container::ui::TransformControls&);
  void appendLightEditTelemetry(nlohmann::json&) const;
  void queueCaptureLightEvent(const container::temporal::CaptureEvent&);
  void processCaptureLightEvent();
  [[nodiscard]] EditableLightId resolveCaptureLightTarget(const container::temporal::CaptureLightTarget&) const;
  [[nodiscard]] std::optional<container::geometry::gltf::AnimatedCameraState> evaluateGltfAnimationCamera() const;
  bool applyGltfAnimationCamera();
  void updateGltfDeformation();
  void prepareGltfDeformationFrame(uint32_t imageIndex);
  void commitGltfDeformationFrame();
  uint64_t gltfDeformationGraphIdentity_{};
  uint64_t gltfDeformationSourceRevision_{};
  uint64_t gltfDeformationTopologyRevision_{};
  size_t gltfDeformationVertexCount_{};
  uint32_t gltfDeformationImageCount_{};
  std::optional<uint32_t> gltfDeformationSubmittedEpoch_{};
  void publishSceneEdit();
  void refreshSceneEditView();
  void applyEditHistoryRequest();
  void validateSceneNodeTransform(uint32_t node, const glm::mat4 &proposed);
  void requireEditableSceneNode(uint32_t node) const;
  void validateSceneNodeReparent(uint32_t node, std::optional<uint32_t> parent,
                                 const glm::mat4 &local);
  struct SceneEditSelection {
    uint32_t root, mesh, bim;
    EditableLightId light;
    bool sectionEditable;
    std::shared_ptr<const container::scene::AuthoredLightBinding> lightBinding;
  };
  [[nodiscard]] SceneEditSelection sceneEditSelection() const;
  void restoreSceneEditSelection(const SceneEditSelection &selection);
  struct VisibilityLightSelection {
    EditableLightId light;
    std::shared_ptr<const container::scene::AuthoredLightBinding> binding;
    uint32_t node;
    uint64_t nodeIncarnation, graphIdentity, assetIdentity;
    size_t scene;
  };
  [[nodiscard]] std::optional<VisibilityLightSelection> selectedLightUnder(uint32_t ancestor) const;
  [[nodiscard]] bool sceneEditSelectionVacant() const;
  std::optional<VisibilityLightSelection> pendingVisibilityLightSelection_;
#if CONTAINER_HAS_JOLT
  std::unique_ptr<container::physics::PhysicsScene> physicsScene_;
  std::unique_ptr<container::physics::PhysicsElementBindings> physicsElements_;
#endif
  struct PhysicsCaptureAction {
    std::optional<uint32_t> primaryNode;
    uint32_t bimObject{std::numeric_limits<uint32_t>::max()};
    std::string attach, action;
    std::shared_ptr<const container::temporal::CapturePhysicsJointCreate> jointCreate;
    std::string jointAction;
    std::optional<float> jointMotorVelocity;
    std::shared_ptr<const container::physics::PhysicsBodySettings> bodySettings;
  };
  std::vector<PhysicsCaptureAction> pendingPhysicsActions_;
  uint64_t physicsBimPublication_{0};
  glm::vec3 physicsBimRootTranslation_{0.0f};
  double pendingPhysicsDeltaSeconds_{0.0};
  PhysicsDemoNodes physicsDemoNodes_{};
  std::string physicsError_;
  std::optional<uint32_t> physicsJointFirstNode_;
  uint64_t physicsJointFirstBody_{0};
  uint64_t physicsJointFirstGraph_{0};
  bool physicsJointFirstIsWorld_{false};
  uint64_t physicsSelectedJoint_{0};
  void presentPhysicsControls();
  void advancePhysics();
  void pausePhysicsForTransformEdit(uint32_t node);
  [[nodiscard]] bool applySceneNodeTransform(
      uint32_t node, const container::ui::TransformControls &controls);
  void clearPhysicsBindings();
  void createPhysicsDemo();
  void attachPhysicsBody(uint32_t node, const container::physics::PhysicsBodySettings &settings);
  void attachBimPhysicsBody(uint32_t object, const container::physics::PhysicsBodySettings &settings);
  void synchronizeBimPhysicsBindings();
  void publishBimPhysicsTransforms();
  void performPhysicsAction(std::string_view action, std::optional<uint32_t> primaryNode,
                            uint32_t bimObject);
  void appendPhysicsTelemetry(nlohmann::json &json) const;
  void appendGltfAnimationTelemetry(nlohmann::json &json) const;
  void appendGltfDeformationTelemetry(nlohmann::json &json) const;
  float gltfDeformationMaxPositionDelta_{};
  bool gltfDeformationHistoryReset_{true};
  bool gltfDeformationCurrentBoundToGpu_{};
  bool gltfDeformationPreviousBoundToGpu_{};
  SceneState sceneState_{};
  DebugRenderState debugState_{};
  RenderSurfaceInteractionController interactionController_{};
  uint32_t hoveredMeshNode_{container::scene::SceneGraph::kInvalidNode};
  uint32_t hoveredBimObjectIndex_{std::numeric_limits<uint32_t>::max()};
  uint32_t selectedBimObjectIndex_{std::numeric_limits<uint32_t>::max()};
  BimInspectionCache bimInspectionCache_{};
  struct BimTwinReplayState {
    struct FileVersion {
      std::array<uint64_t, 2> modified{};
      uintmax_t bytes{};
      uint64_t volume{};
      std::array<uint64_t, 2> fileId{};
      [[nodiscard]] static FileVersion observe(const std::filesystem::path& path);
      bool operator==(const FileVersion&) const = default;
    };
    struct FollowUpdate {
      std::optional<FileVersion> version;
      std::shared_ptr<const robotics::TwinReplay> snapshot;
      std::string error;
    };
    struct IndexedHistory {
      std::shared_ptr<const robotics::TwinHistoryInfo> info;
      robotics::TwinHistoryRange window;
      std::optional<robotics::TwinHistoryRange> selection;
      uint64_t draftFirst{}, draftLast{};
      bool windowIsManual{};
      std::string error, rangeError;

      [[nodiscard]] static bool sameBounds(const robotics::TwinHistoryRange& a,
          const robotics::TwinHistoryRange& b) noexcept {
        return a.firstTimestampNanoseconds == b.firstTimestampNanoseconds &&
               a.lastTimestampNanoseconds == b.lastTimestampNanoseconds;
      }
      [[nodiscard]] bool readyAt(uint64_t time) const noexcept {
        return windowIsManual == selection.has_value() && (!selection || sameBounds(*selection, window)) &&
               time >= window.firstTimestampNanoseconds && time <= window.lastTimestampNanoseconds;
      }
    };
    const BimManager* checkedModel{};
    const robotics::BimSensorLabelMap* checkedLabels{};
    uint64_t checkedRevision{};
    bool playing{};
    bool followLatest{};
    std::string sourceError;
    std::string followError;
    std::shared_ptr<const robotics::TwinReplay> replay;
    std::filesystem::path recordingPath, followPath;
    uint64_t latestReceiptTimestamp{};
    std::chrono::steady_clock::time_point receiptAnchor;
    std::optional<FileVersion> watchedVersion;
    std::chrono::steady_clock::time_point nextFollowPoll;
    std::future<std::optional<FollowUpdate>> followJob;
    std::optional<IndexedHistory> history;
    std::map<std::string, std::vector<uint32_t>, std::less<>> assetObjects;
    robotics::TwinReplaySample sample;

    [[nodiscard]] uint64_t firstTimestamp() const noexcept {
      if (!history) return replay->firstTimestamp();
      return history->selection ? history->selection->firstTimestampNanoseconds : history->info->firstTimestampNanoseconds;
    }
    [[nodiscard]] uint64_t lastTimestamp() const noexcept {
      if (!history) return replay->lastTimestamp();
      return history->selection ? history->selection->lastTimestampNanoseconds : history->info->lastTimestampNanoseconds;
    }
  };
  std::optional<BimTwinReplayState> bimTwin_;
  struct BimTwinHistoryJob {
    std::shared_ptr<const robotics::TwinHistoryInfo> owner;
    robotics::TwinHistoryRange window;
    bool manual{};
    std::future<app::BimTwinHistoryWindow> result;
  };
  std::optional<BimTwinHistoryJob> bimTwinHistoryJob_;
  struct BimEquipmentSession;
  std::shared_ptr<BimEquipmentSession> bimEquipment_;
  struct LiveRobotSensorState;
  std::shared_ptr<LiveRobotSensorState> liveRobotSensors_;
  struct VideoReviewState;
  std::shared_ptr<VideoReviewState> videoReview_;
  struct VideoExportState;
  std::shared_ptr<VideoExportState> videoExport_;
  struct LiveCamerasState;
  std::shared_ptr<LiveCamerasState> liveCameras_;
  struct RetiredCameraWorkspaces;
  std::shared_ptr<RetiredCameraWorkspaces> retiredCameraWorkspaces_;
  struct CameraPlacementState;
  std::shared_ptr<CameraPlacementState> cameraPlacement_;
  struct PhotoRegistrationState;
  std::shared_ptr<PhotoRegistrationState> photoRegistration_;
  struct DatasetRecipeSession;
  std::shared_ptr<DatasetRecipeSession> datasetRecipe_;
  struct DatasetCaptureSession;
  std::shared_ptr<DatasetCaptureSession> datasetCapture_;
  std::optional<geometry::gltf::AnimatedCameraState> photoRegistrationCamera_;
  BimClashAnalysis bimClash_;
  using CoordinationChecks = std::vector<util::BimCoordinationCheck>;
  std::shared_ptr<const CoordinationChecks> coordinationChecks_ = std::make_shared<CoordinationChecks>();
  std::optional<util::BimCoordinationRun> pendingCoordination_;
  std::string coordinationRunId_;
  bool coordinationDirty_{};
  struct BimSunHoursState {
    BimSunHoursAnalysis analysis;
    std::shared_ptr<const BimSunHoursResult> overlayResult;
    std::optional<bool> captureVisibility;
    container::gpu::AllocatedBuffer overlayVertices{};
    uint32_t overlayVertexCount{};
  } bimSunHours_;
  struct DdgiBimRoomPlanResult;
  struct DdgiBimRoomPlanning {
    enum class Status { Idle, Planning, Preview, Applied, Rejected };
    const BimManager* model{};
    uint64_t geometryRevision{}, metadataRevision{}, transformRevision{};
    std::string sceneIdentity;
    DdgiSettings base;
    Status status{Status::Idle};
    std::string diagnostic;
    std::stop_source stop;
    std::future<std::shared_ptr<const DdgiBimRoomPlanResult>> job;
    std::shared_ptr<const DdgiBimRoomPlanResult> result;
    bool snapshotMatches(const BimManager* current) const;
  } ddgiBimRoomPlanning_;
  struct RenderSetupPreview;
  std::shared_ptr<RenderSetupPreview> renderSetupPreview_;
  RenderSetupDocument renderSetups_;
  std::filesystem::path renderSetupPath_;
  std::string renderSetupStatus_, renderSetupDiagnostic_;
  std::optional<DisplayGrade> captureDisplayGrade_;
  container::scene::MeshSceneProviderAssetCache meshProviderAssetCache_{};
  struct SelectionNavigationAnchor {
    bool valid{false};
    glm::vec3 point{0.0f};
    float radius{1.0f};
    uint32_t sceneNode{container::scene::SceneGraph::kInvalidNode};
    uint32_t bimObject{std::numeric_limits<uint32_t>::max()};
  };
  SelectionNavigationAnchor selectionNavigationAnchor_{};
  struct HoverPickCache {
    bool valid{false};
    double cursorX{0.0};
    double cursorY{0.0};
    VkExtent2D framebufferExtent{};
    uint32_t selectedMeshNode{container::scene::SceneGraph::kInvalidNode};
    uint32_t selectedBimObjectIndex{std::numeric_limits<uint32_t>::max()};
    uint64_t objectDataRevision{0};
    uint64_t sceneGraphRevision{0};
    uint64_t bimObjectDataRevision{0};
    bool bimTypeFilterEnabled{false};
    std::string bimFilterType{};
    bool bimStoreyFilterEnabled{false};
    std::string bimFilterStorey{};
    std::string bimFilterStoreyId{};
    bool bimMaterialFilterEnabled{false};
    std::string bimFilterMaterial{};
    bool bimDisciplineFilterEnabled{false};
    std::string bimFilterDiscipline{};
    BimDisciplinePreset bimDisciplinePreset{
        static_cast<BimDisciplinePreset>(0u)};
    bool bimPhaseFilterEnabled{false};
    std::string bimFilterPhase{};
    bool bimPhaseTimelineEnabled{false};
    uint32_t bimPhaseTimelineActiveIndex{0};
    bool bimPhaseTimelineShowExisting{true};
    bool bimPhaseTimelineShowNew{true};
    bool bimPhaseTimelineShowDemolished{false};
    bool bimPhaseTimelineGhostFuture{false};
    std::shared_ptr<const std::vector<uint8_t>> bimComponentVisibility;
    bool bimFireRatingFilterEnabled{false};
    std::string bimFilterFireRating{};
    bool bimLoadBearingFilterEnabled{false};
    std::string bimFilterLoadBearing{};
    bool bimStatusFilterEnabled{false};
    std::string bimFilterStatus{};
    bool bimDrawBudgetEnabled{false};
    uint32_t bimDrawBudgetMaxObjects{0};
    bool bimIsolateSelection{false};
    bool bimHideSelection{false};
    bool bimPointCloudVisible{true};
    bool bimCurvesVisible{true};
    BimServiceRouteOverlaySettings bimServiceRoutes{};
    bool overviewTilePicking{false};
    bool sectionPlaneEnabled{false};
    glm::vec4 sectionPlane{0.0f, 1.0f, 0.0f, 0.0f};
    container::gpu::SceneClipState boxClip{};
    bool refreshWithBoxClipReadback{false};
    container::gpu::CameraData cameraData{};
  };
  HoverPickCache hoverPickCache_{};
  struct MeasurementCursorState;
  std::unique_ptr<MeasurementCursorState> measurementCursorState_{};
  struct SurfaceSelectionState;
  std::unique_ptr<SurfaceSelectionState> surfaceSelection_{};
  struct MeasurementThicknessState;
  mutable std::unique_ptr<MeasurementThicknessState> measurementThickness_{};
  struct ComponentAlignmentState;
  std::unique_ptr<ComponentAlignmentState> componentAlignment_{};
  glm::dvec4 measurementRegionViewport_{};
  glm::ivec2 measurementRegionExtent_{};
  std::vector<DrawCommand> hoveredBimDrawCommands_{};
  std::vector<DrawCommand> selectedBimDrawCommands_{};
  std::vector<DrawCommand> hoveredBimNativePointDrawCommands_{};
  std::vector<DrawCommand> selectedBimNativePointDrawCommands_{};
  std::vector<DrawCommand> hoveredBimNativeCurveDrawCommands_{};
  std::vector<DrawCommand> selectedBimNativeCurveDrawCommands_{};
  std::vector<DrawCommand> hoveredBimNativeCurveStrokeDrawCommands_{};
  std::vector<DrawCommand> selectedBimNativeCurveStrokeDrawCommands_{};
  std::vector<DrawCommand> hoveredDrawCommands_{};
  std::vector<DrawCommand> selectedDrawCommands_{};
  struct PrimaryGeometryLods {
    struct Choice {
      uint32_t node{UINT32_MAX};
      uint32_t primitive{UINT32_MAX};
      uint32_t level{0};
    };
    struct Streaming;
    struct StreamingDeleter {
      void operator()(Streaming*) const noexcept;
    };
    scene::SceneAssetId asset;
    uint64_t geometryRevision{};
    container::gpu::AllocatedBuffer buffer;
    VkDeviceSize indexBytes{};
    std::vector<geometry::GeometryLodPrimitive> ranges;
    std::optional<geometry::GeometryLodCacheStats> cacheReport;
    std::vector<Choice> choices;
    std::array<std::vector<DrawCommand>, 10> drawLists;
    std::unique_ptr<Streaming, StreamingDeleter> streaming;
    uint64_t drawRevision{};
    bool attempted{false};
    bool active{false};
  } primaryGeometryLods_;
  void applyPrimaryGeometryLods(FrameRecordParams& frame,
                               const geometry::GeometryLodView& view,
                               float pixelLimit);
  void updatePrimaryGeometryLodStreaming(bool allowWork);
  void clearPrimaryGeometryLods();
  void shutdownPrimaryGeometryLods();
  [[nodiscard]] bool retirePrimaryGeometryLodUploadForModelLoad();
  [[nodiscard]] bool modelLoadPending() const noexcept;
  void writePrimaryGeometryLodTelemetry(nlohmann::json& json) const;
  struct TextureStreaming;
  struct TextureStreamingDeleter {
    void operator()(TextureStreaming*) const noexcept;
  };
  std::unique_ptr<TextureStreaming, TextureStreamingDeleter> textureStreaming_;
  void updateTextureStreaming(const glm::mat4& view, const glm::mat4& projection,
                              VkExtent2D extent);
  void refreshTextureStreamingDescriptors();
  [[nodiscard]] bool retireTextureStreamingForModelLoad();
  [[nodiscard]] VkDeviceSize prepareTextureStreamingForModelAdmission();
  bool prepareTextureStreamingForModelCommit();
  void writeTextureStreamingTelemetry(nlohmann::json& json) const;
  void addPrimaryGeometryDiagnostics(AssetStreamingSummary& summary) const;
  void addTextureStreamingDiagnostics(AssetStreamingSummary& summary) const;
  [[nodiscard]] std::vector<std::optional<AssetStreamingMarker>> textureMaterialMarkers() const;
  [[nodiscard]] AssetStreamingSummary assetStreamingSummary();
  void drawAssetStreamingOverlay(const FrameRecordParams& frame, const glm::mat4& viewProjection);
  void recordAssetRayBuild(uint64_t previousGeneration);
  void collectAssetRayBuildTiming(uint64_t frame, std::span<const RendererPassGpuTiming> timings);
  void writeAssetStreamingTelemetry(nlohmann::json& json) const;
  std::chrono::steady_clock::time_point assetStartupBegin_{};
  float initialSceneMs_{};
  std::optional<float> firstSubmittedMs_;
  std::vector<AssetRayBuildSample> assetRayBuilds_;
  std::string activePrimaryModelPath_{};
  container::app::SceneLightingDefaults sceneLightingDefaults_{};
  container::app::SceneLightingOverrides sceneLightingOverrides_{};
  float activePrimaryImportScale_{1.0f};
  std::string activeAuxiliaryModelPath_{};
  float activeAuxiliaryImportScale_{1.0f};

  // Per-frame synchronisation / bookkeeping.
  struct FrameState {
    std::vector<VkFence> imagesInFlight;
    uint32_t currentFrame{0};
    uint64_t submittedFrameCount{0};
  };
  FrameState frame_{};
  VkFence resetRetiredFrameFence();

  struct HostReadbackSlot {
    container::gpu::AllocatedBuffer readbackBuffer{};
    VkDeviceSize readbackSize{0};
    VkExtent2D extent{};
    VkFormat format{VK_FORMAT_UNDEFINED};
  };

  struct ScreenshotState {
    std::filesystem::path outputPath{};
    std::optional<uint32_t> referenceSampleTarget{};
    bool sceneLinear{false};
    bool sceneData{false};
    bool viewportOnly{false};
    bool interactive{false};
    bool remote{false};
    bool pending{false};
    std::vector<HostReadbackSlot> readbacks{};
  };
  ScreenshotState screenshot_{};
  struct SubmittedBimFloorPlanRecording {
    FrameBimFloorPlanRecording route{};
    bool depthTest{};
  };
  SubmittedBimFloorPlanRecording submittedBimFloorPlanRecording_{};
  std::array<size_t, 2> submittedBimServiceRouteSegments_{};
  struct SceneDataReadbackSlot {
    VkDescriptorSet descriptorSet{VK_NULL_HANDLE};
    HostReadbackSlot readback{};
    bool recorded{false};
  };
  struct SceneDataCaptureState {
    VkDescriptorSetLayout descriptorLayout{VK_NULL_HANDLE};
    VkDescriptorPool descriptorPool{VK_NULL_HANDLE};
    VkPipelineLayout pipelineLayout{VK_NULL_HANDLE};
    container::gpu::ComputePipeline pipeline{};
    std::vector<SceneDataReadbackSlot> slots;
  } sceneDataCapture_{};
  struct SensorCameraBenchmarkSample {
    uint64_t tick{};
    uint64_t sampleIndex{};
    uint64_t rgbReadbackBytes{};
    uint64_t depthLabelsReadbackBytes{};
    uint64_t outputBytes{};
    std::optional<double> gpuSceneRenderMs;
    std::optional<double> gpuCaptureMs;
    std::optional<double> gpuRgbReadbackMs;
    std::optional<double> gpuDepthLabelsReadbackMs;
    double cpuRgbInvalidateMs{};
    double cpuDepthLabelsInvalidateMs{};
    double cpuEncodeMs{};
    double cpuWriteMs{};
  };
  struct SensorCameraBenchmark {
    struct Memory {
      VkDeviceSize allocationBytes{};
      VkDeviceSize deviceLocalBytes{};
    };
    VkQueryPool queryPool{VK_NULL_HANDLE};
    uint32_t timestampValidBits{};
    double timestampPeriodNs{};
    std::string_view timestampStatus{"graphics queue does not support timestamps"};
    Memory latestMemory;
    Memory peakMemory;
    size_t memorySampleCount{};
    std::vector<SensorCameraBenchmarkSample> samples;
  };
  struct SensorCameraObservation {
    container::robotics::SensorCameraFrame frame;
    SensorCameraEye eye;
  };
  struct SensorCameraStereoReadback {
    struct Eye {
      container::robotics::SensorCameraFrame frame;
      std::vector<container::robotics::StereoSurfacePixel> surfaces;
    };
    std::array<std::optional<Eye>, 2> eyes;
  };
  struct SensorCameraOpticalFlowCapture {
    struct Frame {
      container::robotics::SensorCameraFrame camera;
      std::vector<container::robotics::OpticalFlowSurfacePixel> surfaces;
    };
    struct Sequence {
      std::optional<Frame> previous;
      std::map<uint64_t, Frame> pending;
      uint64_t nextSample{};
    };
    std::array<Sequence, 2> eyes;
    // Same order as the resolved entities in the BIM replay.
    std::vector<uint32_t> movingBimInstanceIds;
  };
  struct SensorCameraCaptureState {
    std::filesystem::path directory;
    std::optional<SensorCameraObservation> requested;
    std::optional<container::geometry::gltf::AnimatedCameraState> camera;
    std::vector<std::optional<SensorCameraObservation>> inFlight;
    std::map<uint64_t, SensorCameraStereoReadback> pendingStereo;
    std::optional<SensorCameraOpticalFlowCapture> opticalFlow;
    std::shared_ptr<const BopGeometry> bopGeometry;
    std::vector<container::robotics::BimSensorLabel> labels;
    std::vector<GltfSensorObjectLabel> gltfLabels;
    std::vector<std::vector<container::gpu::ObjectTransformUpdate>> movingBimAuthored;
    container::robotics::BimSceneSource sceneSource;
    container::robotics::SensorLightingGains lighting;
    std::optional<SensorCameraBenchmark> benchmark;
    double metersPerRendererUnit{1.0};
    uint64_t bimRevision{};
    uint64_t bimTransformRevision{};
    bool movingBimChanged{};
    uint64_t gltfGraphIdentity{};
    uint64_t gltfGraphRevision{};
    uint64_t gltfObjectRevision{};
    size_t completed{};
    size_t completedPairs{};
  } sensorCameraCapture_{};
  void bindSensorMovingBim(const BimManager& bim, const container::robotics::BimSensorLabelMap& labels);
  void applySensorMovingBim(uint64_t tick);
  void recordSensorStereoEye(const SensorCameraObservation& observation, std::span<const SceneDataCapturePixel> surfaces);
  void recordSensorOpticalFlow(const SensorCameraObservation& observation, std::span<const SceneDataCapturePixel> surfaces);
  using CameraPlacementReadback =
      std::function<void(std::span<const SceneDataCapturePixel>, std::string_view error)>;
  struct CameraPlacementFrameStamp {
    VkExtent2D extent{};
    uint64_t generation{}, graphIdentity{}, graphRevision{}, objectRevision{};
  };
  struct CameraPlacementReadbackFlight {
    CameraPlacementFrameStamp stamp;
    CameraPlacementReadback callback;
    uint32_t frameSlot{};
  };
  struct CameraPlacementPreviewState {
    std::optional<container::geometry::gltf::AnimatedCameraState> camera;
    VkExtent2D extent{};
    uint64_t generation{}, graphIdentity{};
    CameraPlacementReadback requested;
    std::optional<CameraPlacementReadbackFlight> inFlight;
    bool outdoor{};
    std::shared_ptr<const BimDrawFilter> modelOnlyFilter;
  } cameraPlacementPreview_{};
  [[nodiscard]] const container::geometry::gltf::AnimatedCameraState* renderCameraOverride() const noexcept;
  bool beginViewportNavigation(bool allowNeuralPreview = false);
  std::unique_ptr<ComfyUiFrontendState> comfyUi_;
  std::string mcpCaptureStatus_;
  std::string mcpModelStatus_;
  uint32_t referenceSeriesSamples_{};

  struct DepthVisibilityFrameSlot {
    HostReadbackSlot readback{};
    uint32_t frameSlot{0};
    uint32_t imageIndex{std::numeric_limits<uint32_t>::max()};
    VkExtent2D extent{};
    VkFormat format{VK_FORMAT_UNDEFINED};
    container::gpu::CameraData cameraData{};
    uint64_t objectDataRevision{0};
    uint64_t bimObjectDataRevision{0};
    bool sectionPlaneEnabled{false};
    glm::vec4 sectionPlane{0.0f, 1.0f, 0.0f, 0.0f};
    container::gpu::SceneClipState boxClip{};
    bool bimTypeFilterEnabled{false};
    std::string bimFilterType{};
    bool bimStoreyFilterEnabled{false};
    std::string bimFilterStorey{};
    std::string bimFilterStoreyId{};
    bool bimMaterialFilterEnabled{false};
    std::string bimFilterMaterial{};
    bool bimDisciplineFilterEnabled{false};
    std::string bimFilterDiscipline{};
    BimDisciplinePreset bimDisciplinePreset{
        static_cast<BimDisciplinePreset>(0u)};
    bool bimPhaseFilterEnabled{false};
    std::string bimFilterPhase{};
    bool bimPhaseTimelineEnabled{false};
    uint32_t bimPhaseTimelineActiveIndex{0};
    bool bimPhaseTimelineShowExisting{true};
    bool bimPhaseTimelineShowNew{true};
    bool bimPhaseTimelineShowDemolished{false};
    bool bimPhaseTimelineGhostFuture{false};
    std::shared_ptr<const std::vector<uint8_t>> bimComponentVisibility;
    bool bimFireRatingFilterEnabled{false};
    std::string bimFilterFireRating{};
    bool bimLoadBearingFilterEnabled{false};
    std::string bimFilterLoadBearing{};
    bool bimStatusFilterEnabled{false};
    std::string bimFilterStatus{};
    bool bimDrawBudgetEnabled{false};
    uint32_t bimDrawBudgetMaxObjects{0};
    bool bimIsolateSelection{false};
    bool bimHideSelection{false};
    bool bimPointCloudVisible{true};
    bool bimCurvesVisible{true};
    bool transparentPickDepthValid{false};
    bool pickIdValid{false};
    uint32_t selectedBimObjectIndex{std::numeric_limits<uint32_t>::max()};
    VkFence renderFence{VK_NULL_HANDLE};
    bool valid{false};
  };

  struct DepthVisibilityState {
    std::vector<DepthVisibilityFrameSlot> slots{};
    uint32_t latestFrameSlot{0};
  };
  DepthVisibilityState depthVisibility_{};

  struct TransformDragSession {
    bool active{false};
    uint64_t historyGesture{0};
    uint32_t nodeIndex{std::numeric_limits<uint32_t>::max()};
    container::ui::ViewportTool tool{container::ui::ViewportTool::Select};
    container::ui::TransformSpace space{container::ui::TransformSpace::World};
    container::ui::TransformAxis axis{container::ui::TransformAxis::Free};
    bool snapEnabled{false};
    container::ui::TransformControls startControls{};
    container::ui::SectionPlaneState startSectionPlane{};
    glm::vec3 origin{0.0f};
    float gizmoScale{1.0f};
    glm::vec3 axisX{1.0f, 0.0f, 0.0f};
    glm::vec3 axisY{0.0f, 1.0f, 0.0f};
    glm::vec3 axisZ{0.0f, 0.0f, 1.0f};
    double accumulatedDeltaX{0.0};
    double accumulatedDeltaY{0.0};
  };
  TransformDragSession transformDragSession_{};

  // ---- internal init helpers
  // --------------------------------------------------
  void createRenderPasses();
  void createGraphicsPipelines();
  void ensureGaussianSplatPass();
  void createGaussianSplatPipelines(const std::filesystem::path& shaderDirectory);
  void applyGaussianSplatFootprintFilter(GaussianSplatFootprintFilter filter);
  void prepareGaussianSplatFrame(FrameRecordParams& frame);
  void appendGaussianSplatTelemetry(nlohmann::json& json) const;
  [[nodiscard]] GaussianSplatSceneProviderSyncInput gaussianSplatProviderInput() const;
  [[nodiscard]] GaussianSplatSceneProviderSyncInput gaussianSplatProviderInput(
      const container::scene::SceneManager& manager, const container::scene::SceneGraph& graph,
      const SceneController* controller = nullptr) const;
  PipelineBuildResult buildGraphicsPipelines(
      const std::filesystem::path& shaderDirectory,
      RenderingPassHandle postProcessPass);
  void updateSwapchainRendering(VkFormat previousFormat);
  uint64_t presentationPipelineGeneration_{};
  void destroyGraphicsPipelines();
  void processShaderReload(bool request, bool wait = false);
  std::future<std::shared_ptr<ShaderReloadCandidate>> shaderReloadJob_;
  std::stop_source shaderReloadStop_;
  std::shared_ptr<ShaderReloadCandidate> activeShaderReload_;
  uint64_t shaderReloadGeneration_{};
  bool gpuHierarchyEnabled_{false};
  bool gpuHierarchyPrepared_{false};
  uint32_t gpuHierarchyImage_{};
  std::string gpuHierarchyStatus_{"CPU"};
  std::vector<VkBuffer> gpuHierarchyObjectBuffers_;
  bool gpuObjectUploadDeferred_{false};
  uint64_t cpuObjectUploadBytes_{};
  std::string shaderReloadStatus_;
  void recreateMsaaResources(VkSampleCountFlagBits sampleCount);
  void createCamera();
  void resetCameraForActiveScene();
  void applySceneLightingDefaults();
  void applyLightingOverrides();
  void syncCameraSelectionPivotOverride();
  void initializeScene();
  void buildSceneGraph();
  void createSceneBuffers();
  void createGeometryBuffers();
  void createFrameResources();
  void createScreenReflectionResources();
  void createVolumetricFogResources();
  void applyVolumetricFogSettings(const VolumetricFogSettings&);
  [[nodiscard]] VkExtent2D sceneRenderExtent() const;
  [[nodiscard]] UpscaleResourceRequest currentUpscaleResourceRequest() const;
  void recreateRenderTargets(std::optional<VkFormat> requestedFormat, bool rebuildSceneResources,
                             std::optional<VkExtent2D> offscreenExtent = std::nullopt);
  void recoverFsrFrame(uint32_t imageIndex, std::string_view reason);
  void reconcileUpscaleResources();
  void ensureCameraBuffers();
  void ensureObjectBuffers();
  void syncSceneProviders();

  // ---- per-frame helpers
  // ------------------------------------------------------
  void refreshCameraData();
  void updateCameraBuffer(uint32_t imageIndex);
  void refreshSceneObjectData();
  bool updateObjectBuffer(uint32_t imageIndex, bool deferUploadToGpu = false);
  void publishSceneObjectDescriptors();
  void prepareGpuHierarchyFrame(uint32_t imageIndex);
  void uploadPreparedObjectData(uint32_t imageIndex,std::span<const container::gpu::ObjectData>);
  void updateAllObjectBuffers();
  [[nodiscard]] container::gpu::AllocatedBuffer sceneObjectBuffer(
      uint32_t imageIndex) const;
  [[nodiscard]] size_t sceneObjectCapacity(uint32_t imageIndex) const;
  [[nodiscard]] size_t maxSceneObjectCapacity() const;
  void applyBimSemanticColorMode();
  void startBimClash(const container::ui::BimHardClashRunRequest&,
                     std::optional<double> toleranceMeters = std::nullopt);
  void pollBimClash(bool wait = false);
  void cancelBimClash();
  void publishBimClashUi();
  void processBimClashUi();
  void restoreBimCoordination(const CoordinationChecks&);
  void publishBimCoordination(std::string focusId = {});
  void executeBimCoordination(const ui::BimCoordinationCommand&);
  void finishBimCoordination();
  void collectFederatedCoordinationInputs(std::vector<util::BimCoordinationSource>&,
                                          std::vector<std::string>& keys) const;
  void initializeBimTwinReplay();
  void refreshBimTwinBinding();
  void updateBimTwinFollow();
  void updateBimTwinHistory();
  void drawBimTwinHistoryRange();
  void seekBimTwinReplay(uint64_t time);
  void advanceBimTwinReplay(float seconds);
  void drawBimTwinReplay(const container::ui::GuiPanelBounds& panel);
  void mountBimTwinReplay(std::shared_ptr<const robotics::TwinReplay>, std::filesystem::path recordPath,
                         std::filesystem::path followPath, std::optional<uint64_t> start = {},
                         const app::BimTwinHistoryOpen* history = nullptr);
  [[nodiscard]] const robotics::BimSensorLabelMap* bimTwinModelLabels(std::string_view sourceNamespace) const;
  [[nodiscard]] uint64_t bimTwinEquipmentTime() const;
  void processBimEquipment();
  void processLiveRobotSensors();
  void drawLiveRobotSensors(const container::ui::GuiPanelBounds& panel);
  void drawCameraPlacementWorkspace(const container::ui::GuiPanelBounds& panel);
  void drawLiveRobotOverlay();
  void drawLiveRobotPose(glm::dvec3 position, double yaw, const robotics::TwinSensorFrustum* camera,
                         double metersPerRendererUnit);
  void retireLiveRobotPreviews();
  void drawLocalVideoReview();
  void drawVideoExport();
  void drawLiveCameras();
  void attachLiveCameraUploads(FrameRecordParams&);
  void commitLiveCameraUploads();
  void retireLiveCameraResources();
  void appendLiveCameraTelemetry(nlohmann::json&) const;
  void drawReviewSceneObjects(const ui::GuiPanelBounds&, const glm::dmat4& viewProjection);
  void attachReviewSceneObjectUploads(FrameRecordParams&);
  void commitReviewSceneObjectUploads();
  void retireReviewSceneObjectResources();
  void appendReviewSceneObjectTelemetry(nlohmann::json&) const;
  void restoreReviewSceneObjects(const util::ReviewSceneObjects&);
  void markReviewObjectsSaved();
  [[nodiscard]] bool reviewObjectsDirty() const;
  void applyCaptureReviewObject(const temporal::CaptureReviewObject&);
  void addCaptureReviewRecording(const std::filesystem::path& path);
  void captureReviewSceneObjects(util::ReviewProject&, bool samplePlayingPosition) const;
  void captureReviewCameraLayout(util::ReviewProject&, bool requireReady) const;
  void prepareReviewCameraWorkspaceSwitch();
  void restoreReviewCameraLayout(const util::ReviewProject&);
  void shutdownLiveCameraWorkspaces();
  [[nodiscard]] bool hasReviewCameraLayout() const;
  [[nodiscard]] std::vector<ui::ReviewInspectionCameraCandidate> reviewInspectionCameraEvidenceCandidates() const;
  [[nodiscard]] ui::ReviewInspectionCameraEvidence queryReviewInspectionCameraEvidence(
      const util::ReviewInspectionEvidence&);
  [[nodiscard]] bool isReviewInspectionCameraEvidenceCurrent(const util::ReviewInspectionEvidence&) const;
  void openReviewInspectionCameraEvidence(const util::ReviewInspectionEvidence&);
  [[nodiscard]] const util::ReviewSceneAsset* findReviewCameraAsset(std::string_view id) const;
  void putReviewCameraAsset(util::ReviewSceneAsset asset);
  void placeReviewCameraPanel(std::string_view assetId, const util::ReviewSceneVideo& settings,
                             std::array<double, 2> dimensions);
  [[nodiscard]] bool hasReviewSceneObjects() const;
  void refreshReviewSceneModels();
  [[nodiscard]] bool legacyReviewSceneSourceChanged(std::string_view key) const;
  [[nodiscard]] std::map<uint64_t, std::string> publishReviewSceneBim(std::span<const AuthoredBimInstance> instances);
  void retireReviewSceneBim();
  [[nodiscard]] std::optional<util::ReviewProjectSource> authoredSceneBaseBim() const;
  void attachVideoReviewUpload(FrameRecordParams&);
  void commitVideoReviewUpload();
  void retireVideoReviewResources();
  void appendLiveRobotTelemetry(nlohmann::json& json) const;
  [[nodiscard]] std::optional<glm::dvec3> bimTwinRendererPosition(glm::dvec3 meters) const;
  [[nodiscard]] std::optional<glm::dvec3> bimTwinAssetPosition(std::string_view entity) const;
  [[nodiscard]] nlohmann::json bimTwinCaptureTelemetry() const;
  void selectBimClash(size_t row);
  void saveBimClashViewpoint(size_t row, const std::filesystem::path& path,
                             util::BimCoordinationCheck* check = nullptr,
                             util::BimCoordinationFinding* finding = nullptr);
  void applyCaptureBimClash(const container::temporal::CaptureBimClash&);
  [[nodiscard]] bool bimClashMatchesScene() const;
  void drawBimClearanceReview(const ui::GuiPanelBounds& viewport, const glm::mat4& viewProjection) const;
  [[nodiscard]] bool selectedBimClashMarker(BimCoordinationOverlayClashPair&) const;
  void appendBimClashTelemetry(nlohmann::json&) const;
  void startBimSunHours(const BimSunHoursSettings&);
  void cancelBimSunHours();
  void pollBimSunHours(bool wait = false);
  void publishBimSunHoursUi();
  void processBimSunHoursUi();
  void saveBimSunHours(const std::filesystem::path&) const;
  [[nodiscard]] bool bimSunHoursMatchesScene() const;
  [[nodiscard]] bool bimSunHoursOverlayVisible() const;
  void prepareBimSunHoursOverlay(BimSunHoursOverlay&, const std::function<void()>& retireReaders);
  void applyCaptureBimSunHours(const container::temporal::CaptureBimSunHours&);
  void appendBimSunHoursTelemetry(nlohmann::json&) const;
  void processRenderSetupUi();
  void processReviewProjectUi();
  void processComponentAlignmentUi();
  void processExplodedAssemblyUi();
  [[nodiscard]] bool explodedAssemblyActive() const noexcept;
  void captureExplodedAssemblyViews(util::ReviewProject& project) const;
  void restoreExplodedAssemblyViews(const util::ReviewProject& project);
  void processAssemblyPartsUi();
  void assemblyPartsViewportSelectionChanged() noexcept;
  void drawAssemblyPartsOverlay(const ui::GuiPanelBounds& viewport, const glm::dmat4& viewProjection) const;
  void captureAssemblyPartsReview(util::ReviewProject& project) const;
  void restoreAssemblyPartsReview(const util::ReviewProject& project);
  void validateAssemblyPartsExportPath(const std::filesystem::path& output) const;
  void applyComponentAlignmentRequest(const ui::ComponentAlignmentRequest& request);
  [[nodiscard]] bool componentAlignmentPicking() const;
  void stopComponentAlignmentPick(bool restoreTool);
  void captureComponentAlignmentPick();
  void refreshComponentAlignment();
  [[nodiscard]] std::optional<scene::GeometryAlignmentResult> solveComponentAlignment(
      std::optional<double>& metersPerRendererUnit, std::string& reason) const;
  [[nodiscard]] uint32_t assemblyAlignmentMovingOccurrence(uint32_t pickedNode, std::string& reason) const;
  [[nodiscard]] std::optional<glm::mat4> assemblyAlignmentLocalTransform(
      uint32_t occurrence, const scene::GeometryAlignmentResult& alignment, std::string& reason) const;
  bool applyAssemblyAlignmentTransform(uint32_t occurrence, const scene::GeometryAlignmentResult& alignment,
                                       std::string& reason);
  void restoreReviewInspectionChecks(const util::ReviewProject& project);
  [[nodiscard]] bool hasReviewInspectionChecks() const;
  void reserveReviewInspectionMeasurementIds();
  void processReviewInspectionUi();
  void installReviewInspectionEvidenceUi();
  [[nodiscard]] const ui::ReviewInspectionEvidenceResults& queryReviewInspectionResults(ui::ReviewInspectionEvidenceScope);
  [[nodiscard]] ui::ReviewInspectionEvidenceDetail queryReviewInspectionEvidenceDetail(uint32_t characteristicId);
  void applyReviewInspectionEvidenceRequest(const ui::ReviewInspectionEvidenceRequest&);
  void focusReviewInspectionOccurrence(const util::ReviewMeasurement&, size_t anchorIndex);
  void processIfcFederationUi();
  bool revealSitePoint(glm::dvec3 world);
  void processPhotoRegistration();
  void drawPhotoRegistration(const ui::GuiPanelBounds& workArea, const ui::GuiPanelBounds& viewport);
  void retirePhotoRegistrationPreviews();
  void shutdownPhotoRegistration();
  void processDatasetRecipe();
  void publishDatasetRecipeState();
  void retireDatasetRecipePreview();
  void shutdownDatasetRecipe();
  void processDatasetCapture();
  void appendDatasetReviewTelemetry(nlohmann::json& json) const;
  void retireDatasetCaptureTextures();
  void shutdownDatasetCapture();
  [[nodiscard]] robotics::CameraPlacementCandidate viewportCameraPlacement(VkExtent2D extent,
      double metresPerRendererUnit) const;
  [[nodiscard]] std::filesystem::path photoRegistrationModelPath() const;
  void stopIfcFederation(bool duringShutdown = false);
  void retireIfcSiteMapPreview();
  void refreshIfcSiteMapDrapeViews();
  void locateIfcSiteMapFromViewport(glm::dvec3 project, uint32_t objectIndex,
                                   std::string_view terrainLayerKey = {});
  [[nodiscard]] std::string_view ifcFederationWorkspaceKey() const noexcept;
  [[nodiscard]] std::filesystem::path savedIfcWorkspacePath() const;
  [[nodiscard]] std::vector<IfcCameraCoverageLayer> ifcCameraCoverageLayers() const;
  [[nodiscard]] std::filesystem::path ifcCameraCoverageWorkspacePath() const;
  [[nodiscard]] bool ifcFederationOwnsBimSlot() const noexcept;
  bool readIfcFederationSitePoint(uint32_t objectIndex, glm::dvec3 projectPoint,
                                 BimCoordinateReadout& readout) const;
  [[nodiscard]] bool hasVisibleIfcTerrain() const;
  [[nodiscard]] std::span<const GaussianSplatLayerDraw> siteGaussianSplatDraws() const;
  void updateSiteGaussianTileFrame(const FrameRecordParams& frame);
  [[nodiscard]] scene::SceneProviderBounds visibleNeuralCaptureBounds() const;
  void appendNeuralCaptureTelemetry(nlohmann::json& json) const;
  void ensureRadianceFieldPass();
  void createRadianceFieldPipelines(const std::filesystem::path& shaderDirectory);
  void prepareRadianceFieldFrame(FrameRecordParams& frame);
  [[nodiscard]] RadianceFieldSceneProviderSyncInput radianceFieldProviderInput() const;
  [[nodiscard]] static geometry::gltf::AnimatedCameraState calibratedRenderCamera(
      const robotics::SensorCameraSettings& settings, const glm::dmat4& worldFromCamera,
      double metresPerRendererUnit = 1.0);
  void clearIfcTerrainPick();
  bool selectIfcTerrainAtCursor(uint32_t objectIndex, const container::gpu::CameraData& camera,
      VkExtent2D extent, double x, double y, const container::gpu::SceneClipState& boxClip,
      std::optional<glm::vec4> sectionPlane);
  void applyReviewInspectionRequest(const ui::ReviewInspectionRequest& request);
  void publishReviewInspectionUi();
  void openReviewProject(const std::filesystem::path& path);
  void installReviewProjectSnapshot(container::util::ReviewProject project,
                                    const std::filesystem::path& manualPath);
  void saveReviewProject(const std::filesystem::path& path);
  [[nodiscard]] CapturedReviewProject captureReviewProjectSnapshot(bool forceRevalidation) const;
  [[nodiscard]] container::util::ReviewProject captureReviewProjectRecoverySnapshot() const;
  void initializeReviewRecovery();
  bool offerRecoveryForUnavailableStartupProject(const std::filesystem::path& path,
                                                 std::string_view error);
  void beginReviewRecoveryContext(const container::util::ReviewProjectRecoveryBase& base,
                                  const container::util::ReviewProjectRecoveryCandidate* recovered = nullptr);
  void onReviewProjectManuallySaved(const container::util::ReviewProjectRecoveryBase& base,
                                    const container::util::ReviewProject& saved);
  void guardReviewRecoverySaveTarget(const std::filesystem::path& path) const;
  void processReviewRecoveryUi();
  void updateReviewRecovery(bool force = false);
  void appendReviewRecoveryTelemetry(nlohmann::json&) const;
  void restoreReviewProjectView();
  void revalidateReviewMeasurements(std::vector<container::util::ReviewMeasurement>& measurements,
                                    bool forceMeshQuantities = true) const;
  void refreshReviewMeasurementObservations(bool forceMeshQuantities = false);
  void processSurfaceMeasurementAnnotation();
  bool restoreReviewMeshSelection(const container::util::ReviewMeasurement& measurement);
  void exportReviewMeasurements(const std::filesystem::path& path);
  [[nodiscard]] util::ReviewProject captureReviewTableSnapshot(const std::filesystem::path& output) const;
  [[nodiscard]] std::optional<container::util::ReviewProjectSelection> reviewMeasurementSourceIdentity(bool bim) const;
  void publishReviewProjectUi();
  void appendReviewProjectTelemetry(nlohmann::json&) const;
  [[nodiscard]] PreparedReviewProjectSource prepareReviewProjectSource(
      const container::util::ReviewProjectSource& source, const std::filesystem::path& candidate) const;
  [[nodiscard]] container::util::ReviewProjectSource captureReviewProjectSource(bool bim) const;
  void installReviewPrimarySource(PreparedReviewProjectSource* candidate);
  void installReviewBimSource(PreparedReviewProjectSource& candidate);
  bool replaceSceneModel(const std::string& path, float importScale,
                         container::geometry::GltfLoadResult* projectPrimary,
                         bool keepReviewMeasurements = false);
  void publishRenderSetupUi();
  void handleRenderSetup(const container::ui::RenderSetupRequest&);
  void applyCaptureRenderSetup(const container::temporal::CaptureRenderSetup&);
  void appendRenderSetupTelemetry(nlohmann::json&) const;
  void deactivateRenderSetup();
  void clearRenderSetupDocument();
  void refreshRenderSetupView(bool environmentChanged);
  void activateRenderSetup(const RenderSetupEntry&);
  [[nodiscard]] DisplayGrade effectiveDisplayGrade() const;
  [[nodiscard]] const container::geometry::Model* renderSetupExportGraph(container::scene::SceneGraph&) const;
  void processEnvironmentLoad(bool wait = false);
  uint64_t syncGpuMeasurementContext();
#ifdef CONTAINER_ENABLE_RENDERER_MCP
  void processMcpRequests();
#endif
  void initializeComfyUi(bool scripted = false);
  void processComfyUi();
  void drawComfyUi();
  void retireComfyUiPreview();
  void shutdownComfyUi();
  bool finishComfyUiCapture(std::string error = {});
  bool applyComfyUiEnvironment();
  void applyComfyUiCaptureAction(const container::temporal::CaptureComfyUi& action);
  [[nodiscard]] nlohmann::json comfyUiCaptureTelemetry() const;
  void
  updateFrameDescriptorSets(uint32_t imageIndex = UINT32_MAX,
                            const FrameRecordParams *preparedParams = nullptr);
  void destroyGBufferResources();
  bool growExactOitNodePoolIfNeeded(uint32_t imageIndex);
  HostReadbackSlot& ensureReadbackSlot(
      std::vector<HostReadbackSlot>& readbacks, uint32_t frameSlot);
  void destroyReadbackSlots(std::vector<HostReadbackSlot>& readbacks);
  DepthVisibilityFrameSlot& ensureDepthVisibilityFrameSlot(uint32_t frameSlot);
  DepthVisibilityFrameSlot* depthVisibilityFrameSlot(uint32_t frameSlot);
  [[nodiscard]] const DepthVisibilityFrameSlot* depthVisibilityFrameSlot(
      uint32_t frameSlot) const;
  void invalidateDepthVisibilityFrames();
  void destroyDepthVisibilityFrameSlots();
  void ensureScreenshotReadbackBuffer(uint32_t frameSlot, VkExtent2D extent,
                                      VkFormat format);
  void writePendingScreenshot(uint32_t frameSlot, const FrameRecordParams& params);
  void prepareSceneDataCapture(FrameRecordParams& frame, const glm::mat4& projection, VkExtent2D extent);
  void prepareGltfSensorScene();
  [[nodiscard]] const container::geometry::GltfSourceInventory& cameraGltfSource() const;
  [[nodiscard]] std::vector<std::optional<robotics::GltfSensorLabelIdentity>> cameraGltfObjectIdentities() const;
  void setCameraPlacementView(const robotics::SensorCameraSettings&, const robotics::SensorCameraFrame&,
                              bool outdoor = false);
  void clearCameraPlacementView();
  [[nodiscard]] bool cameraPlacementViewActive() const noexcept { return cameraPlacementPreview_.camera.has_value(); }
  void requestCameraPlacementReadback(const robotics::SensorCameraSettings&, const robotics::SensorCameraFrame&,
                                      CameraPlacementReadback callback, const BimDrawFilter* outdoorFilter);
  [[nodiscard]] BimDrawFilter cameraPlacementBimFilter() const;
  void validateCameraPlacementView(VkExtent2D extent, bool outdoor) const;
  void updateCameraPlacementView();
  void failCameraPlacementView(std::string_view error);
  [[nodiscard]] std::optional<CameraPlacementFrameStamp> prepareCameraPlacementReadback(
      FrameRecordParams&, const glm::mat4& projection);
  void submitCameraPlacementReadback(uint32_t frameSlot, const CameraPlacementFrameStamp& stamp);
  void retireCameraPlacementReadback(uint32_t frameSlot);
  void writeSceneDataCapture(uint32_t frameSlot);
  void destroySceneDataCapture();
  void initializeSensorCameraBenchmark();
  void sampleSensorCameraBenchmarkMemory(SensorCameraBenchmark& benchmark) const;
  void writeSensorCameraBenchmark(double finalFenceWaitMs);
  void submitSensorCameraFrame(uint32_t frameSlot);
  void retireSensorCameraFrame(uint32_t frameSlot);
  void ensureDepthVisibilityReadbackBuffer(uint32_t frameSlot);
  void markDepthVisibilityFrameComplete(uint32_t imageIndex,
                                        uint32_t frameSlot,
                                        bool pickIdWritten);
  [[nodiscard]] bool sampleDepthAtCursor(double cursorX, double cursorY,
                                         float &outDepth);
  [[nodiscard]] bool samplePickDepthAtCursor(double cursorX, double cursorY,
                                             float &outDepth);
  [[nodiscard]] bool sampleDepthAtCursor(double cursorX, double cursorY,
                                         float &outDepth, bool pickDepth);
  [[nodiscard]] bool samplePickIdAtCursor(double cursorX, double cursorY,
                                          uint32_t &outPickId);
  [[nodiscard]] bool depthVisibilityFrameMatchesCurrentState() const;
  void processPendingGuiModelLoadRequest();
  [[nodiscard]] BimDrawFilter currentBimDrawFilter(bool includeTransientVisibility = true) const;
  [[nodiscard]] bool bimObjectVisibleByLayer(uint32_t objectIndex) const;
  [[nodiscard]] container::ui::ViewpointSnapshotState
  currentViewpointSnapshot(bool includeTransientVisibility = true) const;
  bool restoreViewpointSnapshot(
      const container::ui::ViewpointSnapshotState &snapshot);
  void applyCaptureBimViewpoint(const container::temporal::CaptureBimViewpoint &event);
  [[nodiscard]] double bimViewpointMetresPerRendererUnit() const;
  void setBimViewpointVisibility(const container::ui::ViewpointComponentVisibility *visibility);
  std::shared_ptr<const container::ui::ViewpointComponentVisibility> bimViewpointVisibility_{};
  std::shared_ptr<const std::vector<uint8_t>> bimViewpointVisibilityMask_{};
  uint64_t bimViewpointVisibilityRevision_{};
  uint64_t bimViewpointVisibilityGeneration_{};
  struct ConstructionScheduleTaskTargets {
    std::vector<uint32_t> objects;
    size_t resolved{};
    size_t missing{};
    size_t ambiguous{};
  };
  struct ConstructionSchedulePlayback {
    std::optional<util::BimConstructionSchedule> document;
    std::string csvName;
    std::string error;
    bool sourceAvailable{};
    uint64_t metadataRevision{};
    std::vector<ConstructionScheduleTaskTargets> taskTargets;
    std::map<uint32_t, std::vector<size_t>> tasksByObject;
    std::shared_ptr<const std::vector<uint8_t>> mask;
    std::shared_ptr<const std::vector<uint8_t>> combinedMask;
    uint64_t visibilityGeneration{};
  } constructionSchedule_;
  [[nodiscard]] std::optional<util::ReviewProjectSelection> currentConstructionScheduleSource() const;
  void restoreConstructionSchedule(const std::optional<util::BimConstructionSchedule>& document);
  void processConstructionScheduleUi();
  void refreshConstructionSchedule(bool changed = false, bool resolve = false);
  void resolveConstructionScheduleTasks();
  void composeConstructionScheduleVisibility();
  void publishConstructionScheduleUi();
  struct BimTakeoffSession;
  std::shared_ptr<BimTakeoffSession> bimTakeoff_;
  std::shared_ptr<const util::BimTakeoffRecord> bimTakeoffRecord_;
  std::shared_ptr<const util::BimTakeoffRecord> savedBimTakeoff_;
  bool bimTakeoffDirty_{};
  using TakeoffInputs = std::vector<std::pair<util::BimTakeoffRevision, std::filesystem::path>>;
  [[nodiscard]] bool collectFederatedTakeoffInputs(TakeoffInputs& inputs, std::string& unavailable) const;
  void restoreBimTakeoff(const std::optional<util::BimTakeoffRecord>& record);
  void processBimTakeoff(const temporal::CaptureBimTakeoff* replay = nullptr);
  void appendBimTakeoffTelemetry(nlohmann::json&) const;
  struct BimRevisionComparison;
  std::shared_ptr<BimRevisionComparison> bimRevisionComparison_;
  uint64_t bimRevisionVisibilityGeneration_{};
  void pollBimRevisionComparison();
  void stopBimRevisionComparison();
  void processBimRevisionComparisonUi();
  void publishBimRevisionComparisonUi();
  void drawBimRevisionComparison(const container::ui::GuiPanelBounds&, const glm::dmat4&);
  [[nodiscard]] std::shared_ptr<const std::vector<uint8_t>> bimRevisionVisibility(
      std::shared_ptr<const std::vector<uint8_t>> inherited, uint64_t revision) const;
  std::shared_ptr<container::util::ids::BimIdsAnalysis> bimIdsReview_;
  void pollBimIdsValidation();
  void stopBimIdsValidation();
  void processBimIdsValidationUi();
  void publishBimIdsValidationUi();
  void focusBimObject(uint32_t objectIndex);
  void focusMeshNode(uint32_t nodeIndex);
  void presentSceneControls();
  void selectMeshNodeAtCursor(double cursorX, double cursorY);
  void updateMeasurementAtCursor(double cursorX, double cursorY, bool commit);
  void clearMeasurementCandidate();
  [[nodiscard]] std::array<uint64_t, 5> measurementPlacementRevision(bool bim) const;
  [[nodiscard]] ui::MeasurementThicknessPreview probeThicknessAtFace(
      bool bim, uint32_t drawIndex, uint32_t firstIndex, glm::dvec3 barycentric,
      util::ReviewMeasurementThicknessMode mode, glm::dvec3 worldDirection,
      std::optional<double> declaredScale) const;
  [[nodiscard]] std::optional<util::ReviewMeasurement> probeReviewMeasurementThickness(
      const util::ReviewMeasurementAnchor& resolvedEntry, util::ReviewMeasurementThicknessMode mode,
      const std::array<double, 3>& direction, std::optional<double> declaredScale) const;
  [[nodiscard]] std::optional<util::ReviewMeasurementAnchorSource> captureMeasurementAnnotationSource(
      bool bim, uint32_t index, const MeasurementSurfaceHit& surface,
      const MeasurementSnapPoint& snap) const;
  [[nodiscard]] std::optional<util::ReviewMeasurementAnchorSource> captureMeasurementFaceReference(
      bool bim, uint32_t drawIndex, uint32_t firstIndex, const util::ReviewProjectSelection& identity,
      MeasurementSourceFace& face) const;
  [[nodiscard]] util::ReviewMeasurementStatus resolveMeasurementAnnotationAnchor(
      util::ReviewMeasurementAnchor& anchor, bool bim) const;
  [[nodiscard]] util::ReviewMeasurementStatus resolveMeasurementFaceReference(
      const util::ReviewMeasurementAnchorSource& reference, bool bim, MeasurementSourceFace& face,
      uint32_t& drawIndex, std::optional<std::span<const uint32_t>> gltfCandidates = std::nullopt) const;
  [[nodiscard]] std::optional<std::array<uint32_t, 3>> measurementGltfDrawIdentity(uint32_t index) const;
  struct ReviewMeshSelectedFace {
    bool bim;
    uint32_t drawIndex;
    uint32_t firstIndex;
  };
  [[nodiscard]] std::optional<std::vector<ReviewMeshSelectedFace>> reviewMeshSelectedFaces();
  [[nodiscard]] std::optional<util::ReviewMeasurement> captureReviewMeshMeasurement(
      util::ReviewMeasurementKind kind, util::ReviewMeasurementPlane plane,
      std::optional<double> declaredScale);
  [[nodiscard]] util::ReviewMeasurementStatus recalculateReviewMeshMeasurement(
      util::ReviewMeasurement& candidate, bool force) const;
  void synchronizeSurfaceSelection();
  void selectMeasurementSurface(bool bim, uint32_t nodeOrObject, uint32_t firstIndex);
  void editMeasurementSurfaceSelection(container::ui::SurfaceSelectionAction action);
  void refreshSurfaceSelectionPresentation();
  [[nodiscard]] std::vector<MeasurementRegionFace> measurementRegionFaces() const;
  bool beginMeasurementRegion(glm::dvec2 pointer);
  void updateMeasurementRegion(glm::dvec2 pointer);
  void commitMeasurementRegion();
  void cancelMeasurementRegion();
  void editMeasurementRegionBox(container::ui::SurfaceSelectionAction action);
  void measureSelectionInBox();
  void fitMeasurementCircleBoundaries();
  void applyMeasurementRegionHits(MeasurementRegionHits hits, MeasurementSurfaceOperation operation);
  [[nodiscard]] std::string measurementOccurrenceLabel(bool bim, uint32_t index) const;
  [[nodiscard]] std::optional<double> measurementOccurrenceScale(bool bim, uint32_t index) const;
  [[nodiscard]] std::optional<double> gltfMeasurementScale() const;
  [[nodiscard]] std::optional<double> measurementSceneScale() const;
  void selectBimObject(uint32_t objectIndex,
                       std::optional<glm::vec3> anchorPoint = std::nullopt);
  void hoverMeshNodeAtCursor(double cursorX, double cursorY);
  void clearHoveredMeshNode();
  void clearSelectedMeshNode();
  void transformSelectedNodeByDrag(container::ui::ViewportTool tool,
                                   container::ui::TransformSpace space,
                                   container::ui::TransformAxis axis,
                                   bool snapEnabled, double deltaX,
                                   double deltaY);
  [[nodiscard]] std::optional<container::ui::TransformAxis>
  pickTransformGizmoAxisAtCursor(double cursorX, double cursorY) const;
  void recordCommandBuffer(VkCommandBuffer commandBuffer, uint32_t imageIndex,
                           const FrameRecordParams *preparedParams = nullptr);
  [[nodiscard]] FrameRecordParams buildFrameRecordParams(uint32_t imageIndex);
  void ensureExtendedPbrResources();
  void attachActiveTechniqueLifecycle(FrameRecordParams &params);
  void publishFrameRuntimeResourceBindings(uint32_t imageIndex);
  [[nodiscard]] FrameTransformGizmoState buildTransformGizmoState() const;
  [[nodiscard]] RenderSystemContext renderSystemContext();
  void initializeRenderTechnique(RenderTechniqueId requested,
                                 std::string_view requestLabel,
                                 bool validateDisplayOverride = false);
  void requestRenderTechnique(RenderTechniqueId requested);
  void applyPendingRenderTechniqueChange();
  [[nodiscard]] FrameConcurrencyPolicy graphicsConcurrencyPolicy() const;
  void syncGuiRenderEngineOptions();

  // ---- scene helpers
  // ----------------------------------------------------------
  void syncSceneStateFromController();
};

} // namespace container::renderer
